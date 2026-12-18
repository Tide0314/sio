#define _POSIX_C_SOURCE 200809L

#include "sio/persist.h"
#include "internal.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifdef _WIN32
#include <windows.h>
#endif

#define SIO_CHECKPOINT_MAGIC "SIOC"
#define SIO_WAL_MAGIC "SIOW"
#define SIO_CHECKPOINT_HDR_SIZE 16U
#define SIO_CHECKPOINT_FMT_VERSION 1U
#define SIO_WAL_HDR_SIZE 32U
#define SIO_WAL_FMT_VERSION 3U
#define SIO_WAL_FMT_VERSION_LEGACY 2U
#define SIO_MAX_RECORD_BYTES (4U * 1024U * 1024U)

struct sio_wal {
    int fd;
    char *path;
    bool fsync_on_append;
    uint64_t wal_id;
    uint64_t next_seq;
    uint64_t last_seq;
    bool poisoned;
};

static uint32_t crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= (uint32_t)data[i];
        for (int bit = 0; bit < 8; ++bit) {
            const uint32_t mask = (uint32_t)(-(int32_t)(crc & 1U));
            crc = (crc >> 1) ^ (0xEDB88320U & mask);
        }
    }
    return crc;
}

static uint32_t crc32_ieee(const uint8_t *data, size_t len) {
    return ~crc32_update(0xFFFFFFFFU, data, len);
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

/* v3 protects the complete frame header (sequence, generation, length) as
   well as the payload. The CRC field itself is zeroed while computing. v2
   frames remain readable for migration but only their payload is covered. */
static uint32_t wal_frame_crc(const uint8_t hdr[SIO_WAL_HDR_SIZE], const uint8_t *payload, size_t len) {
    const uint32_t ver = decode_u32_le(hdr + 4);
    if (ver == SIO_WAL_FMT_VERSION_LEGACY) {
        return crc32_ieee(payload, len);
    }
    uint8_t header_copy[SIO_WAL_HDR_SIZE];
    memcpy(header_copy, hdr, SIO_WAL_HDR_SIZE);
    encode_u32_le(header_copy + 12, 0U);
    uint32_t crc = crc32_update(0xFFFFFFFFU, header_copy, SIO_WAL_HDR_SIZE);
    crc = crc32_update(crc, payload, len);
    return ~crc;
}

static void encode_u64_le(uint8_t out[8], uint64_t v) {
    for (int i = 0; i < 8; ++i) {
        out[i] = (uint8_t)((v >> (8 * i)) & 0xFFU);
    }
}

static uint64_t decode_u64_le(const uint8_t in[8]) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= (uint64_t)in[i] << (8 * i);
    }
    return value;
}

static sio_status_t write_all_fd(int fd, const uint8_t *buf, size_t len, sio_error_t *err) {
    size_t written = 0;
    while (written < len) {
        const ssize_t n = write(fd, buf + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            sio_error_set(err, SIO_ERR_IO, "write() failed: %s", strerror(errno));
            return SIO_ERR_IO;
        }
        if (n == 0) {
            sio_error_set(err, SIO_ERR_IO, "write() returned 0 before completing the frame");
            return SIO_ERR_IO;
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
            sio_error_set(err, SIO_ERR_IO, "read() failed: %s", strerror(errno));
            return SIO_ERR_IO;
        }
        if (n == 0) {
            break;
        }
        got += (size_t)n;
    }
    *out_read = got;
    return SIO_OK;
}

static sio_status_t fsync_parent_dir(const char *file_path, sio_error_t *err) {
#ifdef _WIN32
    (void)file_path;
    (void)err;
    return SIO_OK;
#else
    const char *slash = strrchr(file_path, '/');
    char *dir = slash
                    ? (slash == file_path ? sio_strdup("/") : sio_strndup(file_path, (size_t)(slash - file_path)))
                    : sio_strdup(".");
    if (!dir) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory duplicating parent directory path");
        return SIO_ERR_OOM;
    }
    sio_status_t st = SIO_OK;
    const int dfd = open(dir, O_RDONLY | O_DIRECTORY);
    if (dfd < 0) {
        sio_error_set(err, SIO_ERR_IO, "Cannot open parent directory '%s': %s", dir, strerror(errno));
        st = SIO_ERR_IO;
    } else {
        if (fsync(dfd) != 0) {
            sio_error_set(err, SIO_ERR_IO, "fsync() parent directory failed: %s", strerror(errno));
            st = SIO_ERR_IO;
        }
        if (close(dfd) != 0 && st == SIO_OK) {
            sio_error_set(err, SIO_ERR_IO, "close() parent directory failed: %s", strerror(errno));
            st = SIO_ERR_IO;
        }
    }
    free(dir);
    return st;
#endif
}

static uint64_t make_wal_id(void) {
    uint64_t id = 0;
#ifndef _WIN32
    const int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) {
        const ssize_t n = read(fd, &id, sizeof(id));
        close(fd);
        if (n == (ssize_t)sizeof(id) && id != 0) {
            return id;
        }
    }
#endif
    static uint64_t fallback_counter = 0;
    ++fallback_counter;
    uint64_t x = (uint64_t)time(NULL) ^ ((uint64_t)getpid() << 32) ^ (uint64_t)(uintptr_t)&id ^ fallback_counter;
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBULL;
    id = x ^ (x >> 31);
    return id != 0 ? id : 1;
}

static char *checkpoint_json(
    const sio_snapshot_t *snap,
    const sio_wal_t *wal,
    const char *config_digest,
    sio_error_t *err) {
    cJSON *root = sio_snapshot_to_cjson(snap);
    if (!root) {
        sio_error_set(err, SIO_ERR_OOM, "Failed building checkpoint JSON");
        return NULL;
    }
    if (wal) {
        cJSON *wm = cJSON_CreateObject();
        if (!wm) {
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_OOM, "Out of memory creating WAL watermark");
            return NULL;
        }
        char id_buf[32];
        char seq_buf[32];
        snprintf(id_buf, sizeof(id_buf), "%llu", (unsigned long long)wal->wal_id);
        snprintf(seq_buf, sizeof(seq_buf), "%llu", (unsigned long long)wal->last_seq);
        bool ok =
            cJSON_AddStringToObject(wm, "wal_id", id_buf) != NULL &&
            cJSON_AddStringToObject(wm, "seq", seq_buf) != NULL;
        if (ok && config_digest) {
            ok = cJSON_AddStringToObject(wm, "config_digest", config_digest) != NULL;
        }
        if (!ok) {
            cJSON_Delete(wm);
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_OOM, "Failed building WAL watermark");
            return NULL;
        }
        if (!sio_cjson_add_take(root, "wal_watermark", wm)) {
            cJSON_Delete(root);
            sio_error_set(err, SIO_ERR_OOM, "Failed attaching WAL watermark");
            return NULL;
        }
    }
    char *raw = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!raw) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory printing checkpoint JSON");
        return NULL;
    }
    char *copy = sio_strdup(raw);
    cJSON_free(raw);
    if (!copy) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying checkpoint JSON");
        return NULL;
    }
    return copy;
}

static sio_status_t save_checkpoint_internal(
    const char *checkpoint_path,
    const sio_snapshot_t *snap,
    sio_wal_t *wal,
    const char *config_digest,
    sio_error_t *err) {
    if (!checkpoint_path || checkpoint_path[0] == '\0' || !snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments saving checkpoint");
        return SIO_ERR_INVALID_ARG;
    }
    char *json = checkpoint_json(snap, wal, config_digest, err);
    if (!json) {
        return err && err->code != SIO_OK ? err->code : SIO_ERR_OOM;
    }
    const size_t json_len = strlen(json);
    if (json_len > SIO_MAX_RECORD_BYTES) {
        sio_free_string(json);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Snapshot exceeds persistence limit");
        return SIO_ERR_JSON_PARSE;
    }

    const size_t path_len = strlen(checkpoint_path);
    if (path_len > SIZE_MAX - 16U) {
        sio_free_string(json);
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Checkpoint path is too long");
        return SIO_ERR_INVALID_ARG;
    }
    char *tmp_path = (char *)malloc(path_len + 16U);
    if (!tmp_path) {
        sio_free_string(json);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating checkpoint temp path");
        return SIO_ERR_OOM;
    }
    snprintf(tmp_path, path_len + 16U, "%s.tmp.XXXXXX", checkpoint_path);
    const int fd = mkstemp(tmp_path);
    if (fd < 0) {
        sio_error_set(err, SIO_ERR_IO, "Cannot create temp checkpoint: %s", strerror(errno));
        free(tmp_path);
        sio_free_string(json);
        return SIO_ERR_IO;
    }
    /* Keep mkstemp's owner-only 0600 mode: checkpoints may contain sensitive
       world state and must not bypass the process umask. */
    uint8_t hdr[SIO_CHECKPOINT_HDR_SIZE];
    memcpy(hdr, SIO_CHECKPOINT_MAGIC, 4);
    encode_u32_le(hdr + 4, SIO_CHECKPOINT_FMT_VERSION);
    encode_u32_le(hdr + 8, (uint32_t)json_len);
    encode_u32_le(hdr + 12, crc32_ieee((const uint8_t *)json, json_len));

    sio_status_t st = write_all_fd(fd, hdr, sizeof(hdr), err);
    if (st == SIO_OK) {
        st = write_all_fd(fd, (const uint8_t *)json, json_len, err);
    }
    sio_free_string(json);
    if (st == SIO_OK && fsync(fd) != 0) {
        sio_error_set(err, SIO_ERR_IO, "fsync() checkpoint failed: %s", strerror(errno));
        st = SIO_ERR_IO;
    }
    if (close(fd) != 0 && st == SIO_OK) {
        sio_error_set(err, SIO_ERR_IO, "close() checkpoint failed: %s", strerror(errno));
        st = SIO_ERR_IO;
    }
    if (st == SIO_OK) {
#ifdef _WIN32
        if (!MoveFileExA(tmp_path, checkpoint_path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            sio_error_set(err, SIO_ERR_IO, "MoveFileExA() checkpoint replace failed: error %lu",
                          (unsigned long)GetLastError());
            st = SIO_ERR_IO;
        }
#else
        if (rename(tmp_path, checkpoint_path) != 0) {
            sio_error_set(err, SIO_ERR_IO, "rename() checkpoint failed: %s", strerror(errno));
            st = SIO_ERR_IO;
        }
#endif
    }
    if (st != SIO_OK) {
        (void)unlink(tmp_path);
        free(tmp_path);
        return st;
    }
    free(tmp_path);
    st = fsync_parent_dir(checkpoint_path, err);
    return st;
}

sio_status_t sio_persist_save_snapshot(
    const char *checkpoint_path,
    const sio_snapshot_t *snap,
    sio_error_t *err) {
    sio_error_clear(err);
    return save_checkpoint_internal(checkpoint_path, snap, NULL, NULL, err);
}

static sio_status_t prepare_wal_for_checkpoint(sio_wal_t *wal, sio_error_t *err) {
    if (!wal) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "WAL is required for a watermarked checkpoint");
        return SIO_ERR_INVALID_ARG;
    }
    if (wal->poisoned) {
        sio_error_set(err, SIO_ERR_IO, "WAL handle is unusable after an I/O failure");
        return SIO_ERR_IO;
    }
    /* The checkpoint watermark may only cover WAL records that are durable.
       In particular fsync_on_append=false permits batching until this point. */
    if (fsync(wal->fd) != 0) {
        wal->poisoned = true;
        sio_error_set(err, SIO_ERR_IO, "fsync() WAL before checkpoint failed: %s", strerror(errno));
        return SIO_ERR_IO;
    }
    return SIO_OK;
}

sio_status_t sio_persist_save_checkpoint(
    const char *checkpoint_path,
    const sio_snapshot_t *snap,
    sio_wal_t *wal,
    sio_error_t *err) {
    sio_error_clear(err);
    const sio_status_t wst = prepare_wal_for_checkpoint(wal, err);
    if (wst != SIO_OK) {
        return wst;
    }
    return save_checkpoint_internal(checkpoint_path, snap, wal, NULL, err);
}

sio_status_t sio_persist_save_engine_checkpoint(
    const char *checkpoint_path,
    const sio_engine_t *engine,
    sio_wal_t *wal,
    sio_error_t *err) {
    sio_error_clear(err);
    if (!checkpoint_path || checkpoint_path[0] == '\0' || !engine || !wal) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments saving engine checkpoint");
        return SIO_ERR_INVALID_ARG;
    }
    const sio_snapshot_t *snap = sio_engine_snapshot(engine);
    if (!snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Engine has no snapshot to checkpoint");
        return SIO_ERR_INVALID_ARG;
    }
    char digest[33];
    sio_engine_config_digest(engine, digest);
    const sio_status_t wst = prepare_wal_for_checkpoint(wal, err);
    sio_status_t st = wst;
    if (st == SIO_OK) {
        st = save_checkpoint_internal(checkpoint_path, snap, wal, digest, err);
    }
    sio_snapshot_release(snap);
    return st;
}

typedef struct {
    bool has_watermark;
    uint64_t wal_id;
    uint64_t seq;
    bool has_config_digest;
    char config_digest[33];
} sio_checkpoint_meta_t;

static sio_status_t load_checkpoint_internal(
    const char *checkpoint_path,
    const sio_snapshot_t **out_snap,
    sio_checkpoint_meta_t *out_meta,
    sio_error_t *err) {
    if (out_snap) {
        *out_snap = NULL;
    }
    if (out_meta) {
        memset(out_meta, 0, sizeof(*out_meta));
    }
    if (!checkpoint_path || !out_snap) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments loading checkpoint");
        return SIO_ERR_INVALID_ARG;
    }

    const int fd = open(checkpoint_path, O_RDONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            sio_error_set(err, SIO_ERR_NOT_FOUND, "Checkpoint not found: %s", checkpoint_path);
            return SIO_ERR_NOT_FOUND;
        }
        sio_error_set(err, SIO_ERR_IO, "Cannot open checkpoint '%s': %s", checkpoint_path, strerror(errno));
        return SIO_ERR_IO;
    }

    uint8_t hdr[SIO_CHECKPOINT_HDR_SIZE];
    size_t got = 0;
    sio_status_t st = read_exact_or_eof(fd, hdr, sizeof(hdr), &got, err);
    if (st != SIO_OK) {
        close(fd);
        return st;
    }
    if (got != sizeof(hdr) || memcmp(hdr, SIO_CHECKPOINT_MAGIC, 4) != 0) {
        close(fd);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Corrupted checkpoint header");
        return SIO_ERR_JSON_PARSE;
    }
    const uint32_t fmt_ver = decode_u32_le(hdr + 4);
    const uint32_t len = decode_u32_le(hdr + 8);
    const uint32_t expected_crc = decode_u32_le(hdr + 12);
    if (fmt_ver != SIO_CHECKPOINT_FMT_VERSION || len == 0 || len > SIO_MAX_RECORD_BYTES) {
        close(fd);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid checkpoint framing");
        return SIO_ERR_JSON_PARSE;
    }

    char *buf = (char *)malloc((size_t)len + 1U);
    if (!buf) {
        close(fd);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory loading checkpoint");
        return SIO_ERR_OOM;
    }
    st = read_exact_or_eof(fd, (uint8_t *)buf, len, &got, err);
    if (st == SIO_OK && got != len) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Truncated checkpoint payload");
        st = SIO_ERR_JSON_PARSE;
    }
    if (st == SIO_OK) {
        uint8_t extra = 0;
        size_t extra_read = 0;
        st = read_exact_or_eof(fd, &extra, 1, &extra_read, err);
        if (st == SIO_OK && extra_read != 0) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Checkpoint has trailing data");
            st = SIO_ERR_JSON_PARSE;
        }
    }
    close(fd);
    if (st != SIO_OK) {
        free(buf);
        return st;
    }
    buf[len] = '\0';
    if (crc32_ieee((const uint8_t *)buf, len) != expected_crc) {
        free(buf);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Checkpoint CRC32 mismatch");
        return SIO_ERR_JSON_PARSE;
    }

    cJSON *root = cJSON_ParseWithOpts(buf, NULL, true);
    free(buf);
    if (!root || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid checkpoint JSON");
        return SIO_ERR_JSON_PARSE;
    }
    st = sio_snapshot_from_cjson(root, out_snap, err);
    if (st != SIO_OK) {
        cJSON_Delete(root);
        return st;
    }

    sio_checkpoint_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    const cJSON *wm = cJSON_GetObjectItemCaseSensitive(root, "wal_watermark");
    if (wm) {
        const cJSON *id_j = cJSON_GetObjectItemCaseSensitive(wm, "wal_id");
        const cJSON *seq_j = cJSON_GetObjectItemCaseSensitive(wm, "seq");
        if (!cJSON_IsObject(wm) || !sio_u64_from_cjson(id_j, &meta.wal_id) ||
            !sio_u64_from_cjson(seq_j, &meta.seq)) {
            cJSON_Delete(root);
            sio_snapshot_release(*out_snap);
            *out_snap = NULL;
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WAL watermark in checkpoint");
            return SIO_ERR_JSON_PARSE;
        }
        meta.has_watermark = true;
        const cJSON *cd = cJSON_GetObjectItemCaseSensitive(wm, "config_digest");
        if (cd) {
            bool digest_ok = cJSON_IsString(cd) && cd->valuestring && strlen(cd->valuestring) == 32;
            if (digest_ok) {
                for (size_t i = 0; i < 32; ++i) {
                    const char c = cd->valuestring[i];
                    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
                        digest_ok = false;
                        break;
                    }
                }
            }
            if (!digest_ok) {
                cJSON_Delete(root);
                sio_snapshot_release(*out_snap);
                *out_snap = NULL;
                sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid config_digest in checkpoint watermark");
                return SIO_ERR_JSON_PARSE;
            }
            memcpy(meta.config_digest, cd->valuestring, 33);
            meta.has_config_digest = true;
        }
    }
    cJSON_Delete(root);
    if (out_meta) {
        *out_meta = meta;
    }
    return SIO_OK;
}

sio_status_t sio_persist_load_snapshot(
    const char *checkpoint_path,
    const sio_snapshot_t **out_snap,
    sio_error_t *err) {
    sio_error_clear(err);
    sio_checkpoint_meta_t ignored;
    return load_checkpoint_internal(checkpoint_path, out_snap, &ignored, err);
}

/*
 * Scan (and optionally repair) a WAL. Frames are:
 *   magic[4] | version u32 | payload_len u32 | crc32(payload) u32 |
 *   sequence u64 | wal_id u64 | payload
 * All integers in frames are little-endian. Sequence starts at 1 for each
 * WAL generation. A torn/corrupt final frame is truncated to the last valid
 * boundary; mid-file corruption is an error.
 */
static sio_status_t scan_wal_fd(
    int fd,
    bool repair,
    uint64_t *out_wal_id,
    uint64_t *out_last_seq,
    uint64_t *out_valid_end,
    bool *out_truncated,
    sio_error_t *err) {
    if (out_wal_id) *out_wal_id = 0;
    if (out_last_seq) *out_last_seq = 0;
    if (out_valid_end) *out_valid_end = 0;
    if (out_truncated) *out_truncated = false;
    struct stat st_buf;
    if (fstat(fd, &st_buf) != 0) {
        sio_error_set(err, SIO_ERR_IO, "fstat() WAL failed: %s", strerror(errno));
        return SIO_ERR_IO;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        sio_error_set(err, SIO_ERR_IO, "lseek() WAL failed: %s", strerror(errno));
        return SIO_ERR_IO;
    }
    const off_t file_size = st_buf.st_size;
    off_t offset = 0;
    uint64_t file_wal_id = 0;
    uint64_t last_seq = 0;
    uint64_t expected_seq = 1;
    bool have_record = false;
    bool truncated = false;

    while (offset < file_size) {
        uint8_t hdr[SIO_WAL_HDR_SIZE];
        size_t got = 0;
        sio_status_t rd = read_exact_or_eof(fd, hdr, sizeof(hdr), &got, err);
        if (rd != SIO_OK) {
            return rd;
        }
        if (got == 0) {
            break;
        }
        if (got < sizeof(hdr)) {
            truncated = true;
            break;
        }
        const uint32_t hdr_version = decode_u32_le(hdr + 4);
        if (memcmp(hdr, SIO_WAL_MAGIC, 4) != 0 ||
            (hdr_version != SIO_WAL_FMT_VERSION && hdr_version != SIO_WAL_FMT_VERSION_LEGACY)) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Corrupted WAL record header at offset %lld",
                          (long long)offset);
            return SIO_ERR_JSON_PARSE;
        }
        const uint32_t len = decode_u32_le(hdr + 8);
        const uint32_t expected_crc = decode_u32_le(hdr + 12);
        if (len == 0 || len > SIO_MAX_RECORD_BYTES) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WAL record length at offset %lld",
                          (long long)offset);
            return SIO_ERR_JSON_PARSE;
        }
        if ((uint64_t)len > (uint64_t)(file_size - offset - (off_t)sizeof(hdr))) {
            truncated = true;
            break;
        }
        char *payload = (char *)malloc((size_t)len + 1U);
        if (!payload) {
            sio_error_set(err, SIO_ERR_OOM, "Out of memory reading WAL record");
            return SIO_ERR_OOM;
        }
        rd = read_exact_or_eof(fd, (uint8_t *)payload, len, &got, err);
        if (rd != SIO_OK) {
            free(payload);
            return rd;
        }
        if (got < len) {
            free(payload);
            truncated = true;
            break;
        }
        payload[len] = '\0';
        if (wal_frame_crc(hdr, (const uint8_t *)payload, len) != expected_crc) {
            free(payload);
            if (offset + (off_t)sizeof(hdr) + (off_t)len == file_size) {
                /* A torn final record is recoverable; a complete damaged
                   record in the middle of the log is corruption. */
                truncated = true;
                break;
            }
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Mid-file WAL CRC32 corruption at offset %lld",
                          (long long)offset);
            return SIO_ERR_JSON_PARSE;
        }
        const uint64_t seq = decode_u64_le(hdr + 16);
        const uint64_t rec_wal_id = decode_u64_le(hdr + 24);
        if (!have_record) {
            file_wal_id = rec_wal_id;
        }
        if (rec_wal_id != file_wal_id || seq != expected_seq || seq == UINT64_MAX) {
            free(payload);
            sio_error_set(err, SIO_ERR_JSON_PARSE,
                          "Invalid WAL sequence or generation at offset %lld", (long long)offset);
            return SIO_ERR_JSON_PARSE;
        }
        free(payload);
        have_record = true;
        last_seq = seq;
        expected_seq = seq + 1;
        offset += (off_t)sizeof(hdr) + (off_t)len;
    }

    if (truncated && repair) {
        if (ftruncate(fd, (off_t)offset) != 0) {
            sio_error_set(err, SIO_ERR_IO, "Cannot truncate torn WAL tail: %s", strerror(errno));
            return SIO_ERR_IO;
        }
        if (fsync(fd) != 0) {
            sio_error_set(err, SIO_ERR_IO, "fsync() after WAL repair failed: %s", strerror(errno));
            return SIO_ERR_IO;
        }
    }
    if (out_wal_id) *out_wal_id = have_record ? file_wal_id : 0;
    if (out_last_seq) *out_last_seq = last_seq;
    if (out_valid_end) *out_valid_end = (uint64_t)offset;
    if (out_truncated) *out_truncated = truncated;
    return SIO_OK;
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

    const int fd = open(wal_path, O_RDWR | O_CREAT | O_APPEND, 0644);
    if (fd < 0) {
        sio_error_set(err, SIO_ERR_IO, "Cannot open WAL '%s': %s", wal_path, strerror(errno));
        return SIO_ERR_IO;
    }
    struct stat before;
    if (fstat(fd, &before) != 0) {
        sio_error_set(err, SIO_ERR_IO, "fstat() WAL failed: %s", strerror(errno));
        close(fd);
        return SIO_ERR_IO;
    }
    const bool was_empty = before.st_size == 0;
    uint64_t wal_id = 0, last_seq = 0, valid_end = 0;
    bool truncated = false;
    sio_status_t st = scan_wal_fd(fd, true, &wal_id, &last_seq, &valid_end, &truncated, err);
    if (st != SIO_OK) {
        close(fd);
        return st;
    }
    if (wal_id == 0) {
        wal_id = make_wal_id();
    }
    if (was_empty && fsync_on_append) {
        if (fsync(fd) != 0) {
            sio_error_set(err, SIO_ERR_IO, "fsync() new WAL failed: %s", strerror(errno));
            close(fd);
            return SIO_ERR_IO;
        }
        st = fsync_parent_dir(wal_path, err);
        if (st != SIO_OK) {
            close(fd);
            return st;
        }
    }
    sio_wal_t *wal = (sio_wal_t *)calloc(1, sizeof(sio_wal_t));
    if (!wal) {
        close(fd);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory allocating WAL handle");
        return SIO_ERR_OOM;
    }
    wal->fd = fd;
    wal->path = sio_strdup(wal_path);
    wal->fsync_on_append = fsync_on_append;
    wal->wal_id = wal_id;
    wal->last_seq = last_seq;
    wal->next_seq = last_seq + 1;
    wal->poisoned = false;
    if (!wal->path) {
        close(fd);
        free(wal);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying WAL path");
        return SIO_ERR_OOM;
    }
    (void)truncated;
    *out_wal = wal;
    return SIO_OK;
}

sio_status_t sio_wal_append(sio_wal_t *wal, const sio_input_t *input, sio_error_t *err) {
    sio_error_clear(err);
    if (!wal || !input) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid arguments in sio_wal_append");
        return SIO_ERR_INVALID_ARG;
    }
    if (wal->poisoned) {
        sio_error_set(err, SIO_ERR_IO, "WAL handle is unusable after an I/O failure; recover/reopen it");
        return SIO_ERR_IO;
    }
    if (wal->next_seq == UINT64_MAX) {
        sio_error_set(err, SIO_ERR_VERSION_EXHAUSTED, "WAL sequence space exhausted");
        return SIO_ERR_VERSION_EXHAUSTED;
    }
    char *json = sio_input_to_json_string(input, false, err);
    if (!json) {
        return err && err->code != SIO_OK ? err->code : SIO_ERR_OOM;
    }
    const size_t len = strlen(json);
    if (len > SIO_MAX_RECORD_BYTES) {
        sio_free_string(json);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WAL input exceeds record size limit");
        return SIO_ERR_JSON_PARSE;
    }
    const uint64_t seq = wal->next_seq;
    uint8_t *frame = (uint8_t *)malloc(SIO_WAL_HDR_SIZE + len);
    if (!frame) {
        sio_free_string(json);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory staging WAL frame");
        return SIO_ERR_OOM;
    }
    memcpy(frame, SIO_WAL_MAGIC, 4);
    encode_u32_le(frame + 4, SIO_WAL_FMT_VERSION);
    encode_u32_le(frame + 8, (uint32_t)len);
    encode_u32_le(frame + 12, 0U);
    encode_u64_le(frame + 16, seq);
    encode_u64_le(frame + 24, wal->wal_id);
    memcpy(frame + SIO_WAL_HDR_SIZE, json, len);
    encode_u32_le(frame + 12, wal_frame_crc(frame, (const uint8_t *)json, len));
    sio_free_string(json);

    const off_t start = lseek(wal->fd, 0, SEEK_END);
    if (start < 0) {
        sio_error_set(err, SIO_ERR_IO, "lseek() WAL failed: %s", strerror(errno));
        free(frame);
        wal->poisoned = true;
        return SIO_ERR_IO;
    }
    sio_status_t st = write_all_fd(wal->fd, frame, SIO_WAL_HDR_SIZE + len, err);
    free(frame);
    if (st == SIO_OK && wal->fsync_on_append && fsync(wal->fd) != 0) {
        sio_error_set(err, SIO_ERR_IO, "fsync() WAL failed: %s", strerror(errno));
        st = SIO_ERR_IO;
    }
    if (st != SIO_OK) {
        wal->poisoned = true;
        if (ftruncate(wal->fd, start) == 0) {
            (void)fsync(wal->fd);
        }
        return st;
    }
    wal->last_seq = seq;
    wal->next_seq = seq + 1;
    return SIO_OK;
}

sio_status_t sio_wal_truncate(sio_wal_t *wal, sio_error_t *err) {
    sio_error_clear(err);
    if (!wal) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid WAL handle");
        return SIO_ERR_INVALID_ARG;
    }
    if (ftruncate(wal->fd, 0) != 0) {
        wal->poisoned = true;
        sio_error_set(err, SIO_ERR_IO, "Failed truncating WAL: %s", strerror(errno));
        return SIO_ERR_IO;
    }
    if (fsync(wal->fd) != 0) {
        wal->poisoned = true;
        sio_error_set(err, SIO_ERR_IO, "fsync() truncated WAL failed: %s", strerror(errno));
        return SIO_ERR_IO;
    }
    /* A new generation id prevents records appended after rotation from
       colliding with the checkpoint watermark of the previous generation. */
    wal->wal_id = make_wal_id();
    wal->next_seq = 1;
    wal->last_seq = 0;
    wal->poisoned = false;
    return SIO_OK;
}

uint64_t sio_wal_last_seq(const sio_wal_t *wal) {
    return wal ? wal->last_seq : 0;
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

static sio_status_t read_wal_frame(
    int fd,
    off_t offset,
    off_t file_size,
    char **out_payload,
    uint32_t *out_len,
    uint64_t *out_seq,
    uint64_t *out_wal_id,
    off_t *out_end,
    sio_error_t *err) {
    if (lseek(fd, offset, SEEK_SET) < 0) {
        sio_error_set(err, SIO_ERR_IO, "lseek() WAL failed: %s", strerror(errno));
        return SIO_ERR_IO;
    }
    uint8_t hdr[SIO_WAL_HDR_SIZE];
    size_t got = 0;
    sio_status_t st = read_exact_or_eof(fd, hdr, sizeof(hdr), &got, err);
    if (st != SIO_OK) {
        return st;
    }
    const uint32_t hdr_version = decode_u32_le(hdr + 4);
    if (got != sizeof(hdr) || memcmp(hdr, SIO_WAL_MAGIC, 4) != 0 ||
        (hdr_version != SIO_WAL_FMT_VERSION && hdr_version != SIO_WAL_FMT_VERSION_LEGACY)) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Corrupted WAL record header at offset %lld",
                      (long long)offset);
        return SIO_ERR_JSON_PARSE;
    }
    const uint32_t len = decode_u32_le(hdr + 8);
    const uint32_t expected_crc = decode_u32_le(hdr + 12);
    if (len == 0 || len > SIO_MAX_RECORD_BYTES || offset + (off_t)sizeof(hdr) + (off_t)len > file_size) {
        sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WAL record length at offset %lld",
                      (long long)offset);
        return SIO_ERR_JSON_PARSE;
    }
    char *payload = (char *)malloc((size_t)len + 1U);
    if (!payload) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory reading WAL record");
        return SIO_ERR_OOM;
    }
    st = read_exact_or_eof(fd, (uint8_t *)payload, len, &got, err);
    if (st != SIO_OK || got != len) {
        free(payload);
        if (st == SIO_OK) {
            sio_error_set(err, SIO_ERR_JSON_PARSE, "WAL record changed while recovering");
        }
        return st == SIO_OK ? SIO_ERR_JSON_PARSE : st;
    }
    payload[len] = '\0';
    if (wal_frame_crc(hdr, (const uint8_t *)payload, len) != expected_crc) {
        free(payload);
        sio_error_set(err, SIO_ERR_JSON_PARSE, "WAL CRC32 mismatch at offset %lld", (long long)offset);
        return SIO_ERR_JSON_PARSE;
    }
    *out_payload = payload;
    *out_len = len;
    *out_seq = decode_u64_le(hdr + 16);
    *out_wal_id = decode_u64_le(hdr + 24);
    *out_end = offset + (off_t)sizeof(hdr) + (off_t)len;
    return SIO_OK;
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
    sio_checkpoint_meta_t meta;
    memset(&meta, 0, sizeof(meta));
    if (checkpoint_path_or_null) {
        sio_error_t load_err = {0};
        const sio_status_t lst = load_checkpoint_internal(checkpoint_path_or_null, &base, &meta, &load_err);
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
        return err && err->code != SIO_OK ? err->code : SIO_ERR_OOM;
    }
    if (meta.has_config_digest) {
        char actual_digest[33];
        sio_engine_config_digest(eng, actual_digest);
        if (strcmp(actual_digest, meta.config_digest) != 0) {
            sio_error_set(
                err,
                SIO_ERR_CONFIG_MISMATCH,
                "Checkpoint config digest does not match the supplied config");
            sio_engine_destroy(eng);
            return SIO_ERR_CONFIG_MISMATCH;
        }
    }
    if (!wal_path_or_null) {
        *out_engine = eng;
        return SIO_OK;
    }

    const int fd = open(wal_path_or_null, O_RDWR);
    if (fd < 0) {
        if (errno == ENOENT) {
            *out_engine = eng;
            return SIO_OK;
        }
        sio_error_set(err, SIO_ERR_IO, "Cannot open WAL '%s': %s", wal_path_or_null, strerror(errno));
        sio_engine_destroy(eng);
        return SIO_ERR_IO;
    }
    struct stat st_buf;
    if (fstat(fd, &st_buf) != 0) {
        sio_error_set(err, SIO_ERR_IO, "fstat() WAL failed: %s", strerror(errno));
        close(fd);
        sio_engine_destroy(eng);
        return SIO_ERR_IO;
    }
    const off_t file_size = st_buf.st_size;
    uint64_t wal_id = 0, last_seq = 0, valid_end = 0;
    bool truncated = false;
    sio_status_t st = scan_wal_fd(fd, true, &wal_id, &last_seq, &valid_end, &truncated, err);
    if (st != SIO_OK) {
        close(fd);
        sio_engine_destroy(eng);
        return st;
    }
    if (wal_id != 0 && meta.has_watermark && wal_id == meta.wal_id && last_seq < meta.seq) {
        sio_error_set(err, SIO_ERR_JSON_PARSE,
                      "WAL ends before its checkpoint watermark (checkpoint seq=%llu, WAL seq=%llu)",
                      (unsigned long long)meta.seq, (unsigned long long)last_seq);
        close(fd);
        sio_engine_destroy(eng);
        return SIO_ERR_JSON_PARSE;
    }

    size_t replayed = 0;
    off_t offset = 0;
    uint64_t first_id = 0;
    uint64_t expected_seq = 1;
    while ((uint64_t)offset < valid_end) {
        char *payload = NULL;
        uint32_t len = 0;
        uint64_t seq = 0;
        uint64_t rec_id = 0;
        off_t next_offset = 0;
        st = read_wal_frame(fd, offset, file_size, &payload, &len, &seq, &rec_id, &next_offset, err);
        if (st != SIO_OK) {
            close(fd);
            sio_engine_destroy(eng);
            return st;
        }
        (void)len;
        if (first_id == 0) {
            first_id = rec_id;
        }
        if (rec_id != first_id || seq != expected_seq) {
            free(payload);
            sio_error_set(err, SIO_ERR_JSON_PARSE, "Invalid WAL sequence during recovery at offset %lld",
                          (long long)offset);
            close(fd);
            sio_engine_destroy(eng);
            return SIO_ERR_JSON_PARSE;
        }
        expected_seq = seq + 1;
        offset = next_offset;

        if (meta.has_watermark && rec_id == meta.wal_id && seq <= meta.seq) {
            free(payload);
            continue;
        }
        sio_input_t in;
        const sio_status_t ist = sio_input_from_json_string(payload, &in, err);
        free(payload);
        if (ist != SIO_OK) {
            close(fd);
            sio_engine_destroy(eng);
            return ist;
        }
        sio_evolution_result_t ev_res;
        memset(&ev_res, 0, sizeof(ev_res));
        const sio_status_t evst = sio_engine_evolve(eng, &in, &ev_res);
        sio_input_free(&in);
        if (evst != SIO_OK || !ev_res.committed) {
            sio_error_t step_err = ev_res.error;
            sio_evolution_result_free(&ev_res);
            close(fd);
            sio_engine_destroy(eng);
            if (step_err.code == SIO_OK) {
                sio_error_set(&step_err, evst != SIO_OK ? evst : SIO_ERR_RULE_FAILED,
                              "WAL input did not commit during recovery");
            }
            if (err) {
                *err = step_err;
            }
            return step_err.code != SIO_OK ? step_err.code : SIO_ERR_RULE_FAILED;
        }
        sio_evolution_result_free(&ev_res);
        replayed++;
    }

    close(fd);
    if (out_replayed_count) *out_replayed_count = replayed;
    if (out_truncated_tail_ignored) *out_truncated_tail_ignored = truncated;
    *out_engine = eng;
    return SIO_OK;
}

/* Single-writer durable facade. */
struct sio_durable_world {
    pthread_mutex_t mutex;
    sio_engine_t *engine;
    sio_wal_t *wal;
    char *checkpoint_path;
    char *wal_path;
    bool failed;
};

sio_status_t sio_durable_world_open(
    const sio_world_config_t *config,
    const sio_snapshot_t *default_initial_or_null,
    const char *checkpoint_path,
    const char *wal_path,
    bool fsync_on_append,
    sio_durable_world_t **out_world,
    sio_error_t *err) {
    if (!config || !checkpoint_path || !wal_path || !out_world) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid argument opening durable world");
        return SIO_ERR_INVALID_ARG;
    }
    *out_world = NULL;
    sio_durable_world_t *world = (sio_durable_world_t *)calloc(1, sizeof(*world));
    if (!world) {
        sio_error_set(err, SIO_ERR_OOM, "Out of memory creating durable world");
        return SIO_ERR_OOM;
    }
    if (pthread_mutex_init(&world->mutex, NULL) != 0) {
        free(world);
        sio_error_set(err, SIO_ERR_IO, "Failed to initialize durable world mutex");
        return SIO_ERR_IO;
    }
    world->checkpoint_path = sio_strdup(checkpoint_path);
    world->wal_path = sio_strdup(wal_path);
    if (!world->checkpoint_path || !world->wal_path) {
        sio_durable_world_destroy(world);
        sio_error_set(err, SIO_ERR_OOM, "Out of memory copying durable world paths");
        return SIO_ERR_OOM;
    }

    sio_engine_t *engine = NULL;
    size_t replayed = 0;
    bool truncated = false;
    sio_status_t st = sio_persist_recover_engine(
        config, default_initial_or_null, checkpoint_path, wal_path, &engine, &replayed, &truncated, err);
    if (st != SIO_OK) {
        sio_durable_world_destroy(world);
        return st;
    }
    sio_wal_t *wal = NULL;
    st = sio_wal_open(wal_path, fsync_on_append, &wal, err);
    if (st != SIO_OK) {
        sio_engine_destroy(engine);
        sio_durable_world_destroy(world);
        return st;
    }
    world->engine = engine;
    world->wal = wal;
    *out_world = world;
    return SIO_OK;
}

void sio_durable_world_destroy(sio_durable_world_t *world) {
    if (!world) {
        return;
    }
    if (world->wal) {
        sio_wal_close(world->wal);
    }
    if (world->engine) {
        sio_engine_destroy(world->engine);
    }
    free(world->checkpoint_path);
    free(world->wal_path);
    pthread_mutex_destroy(&world->mutex);
    free(world);
}

sio_status_t sio_durable_world_evolve(
    sio_durable_world_t *world,
    const sio_input_t *input,
    sio_evolution_result_t *out_result,
    sio_error_t *err) {
    if (!world || !input || !out_result) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid argument evolving durable world");
        return SIO_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&world->mutex);
    if (world->failed) {
        pthread_mutex_unlock(&world->mutex);
        sio_error_set(err, SIO_ERR_IO,
                      "Durable world is failed after an unlogged commit; destroy and reopen from checkpoint/WAL");
        return SIO_ERR_IO;
    }
    sio_status_t st = sio_engine_evolve(world->engine, input, out_result);
    if (st != SIO_OK || !out_result->committed) {
        pthread_mutex_unlock(&world->mutex);
        return st;
    }
    st = sio_wal_append(world->wal, input, err);
    if (st != SIO_OK) {
        world->failed = true;
    }
    pthread_mutex_unlock(&world->mutex);
    return st;
}

sio_status_t sio_durable_world_checkpoint(sio_durable_world_t *world, sio_error_t *err) {
    if (!world) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid durable world");
        return SIO_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&world->mutex);
    if (world->failed) {
        pthread_mutex_unlock(&world->mutex);
        sio_error_set(err, SIO_ERR_IO, "Durable world is failed; cannot checkpoint");
        return SIO_ERR_IO;
    }
    sio_status_t st = sio_persist_save_engine_checkpoint(
        world->checkpoint_path, world->engine, world->wal, err);
    pthread_mutex_unlock(&world->mutex);
    return st;
}

sio_status_t sio_durable_world_checkpoint_and_rotate(sio_durable_world_t *world, sio_error_t *err) {
    if (!world) {
        sio_error_set(err, SIO_ERR_INVALID_ARG, "Invalid durable world");
        return SIO_ERR_INVALID_ARG;
    }
    pthread_mutex_lock(&world->mutex);
    if (world->failed) {
        pthread_mutex_unlock(&world->mutex);
        sio_error_set(err, SIO_ERR_IO, "Durable world is failed; cannot checkpoint");
        return SIO_ERR_IO;
    }
    sio_status_t st = sio_persist_save_engine_checkpoint(
        world->checkpoint_path, world->engine, world->wal, err);
    if (st == SIO_OK) {
        st = sio_wal_truncate(world->wal, err);
    }
    pthread_mutex_unlock(&world->mutex);
    return st;
}

const sio_snapshot_t *sio_durable_world_snapshot(const sio_durable_world_t *world) {
    if (!world) {
        return NULL;
    }
    sio_durable_world_t *w = (sio_durable_world_t *)world;
    pthread_mutex_lock(&w->mutex);
    const sio_snapshot_t *snap = sio_engine_snapshot(w->engine);
    pthread_mutex_unlock(&w->mutex);
    return snap;
}
