// Compression for std/compress (stdlib/compress.qiq): deflate in its three
// wrappings, gzip (RFC 1952), zlib (RFC 1950), and raw (RFC 1951), with zlib
// (vendor/zlib-1.3.2.tar.gz, linked only into programs that use it). Data
// is compressed in one call, or through streams kept by handle, which
// std/net/websocket uses for permessage-deflate (RFC 7692): a stream keeps
// its window from one message to the next.
#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "qiq_runtime.h"
#include "zlib.h"

// zlib's windowBits for each wrapping: 15 bits of window, plus 16 for gzip,
// or negative for raw deflate.
#define QIQ_GZIP 31
#define QIQ_ZLIB 15
#define QIQ_RAW (-15)

// A growing buffer of output.
typedef struct {
    unsigned char *data;
    size_t length;
    size_t capacity;
} QiqOutput;

static void qiq_output_room(QiqOutput *output, size_t wanted) {
    if (output->capacity - output->length >= wanted) return;
    size_t capacity = output->capacity ? output->capacity : 4096;
    while (capacity - output->length < wanted) capacity *= 2;
    unsigned char *grown = realloc(output->data, capacity);
    if (grown == NULL) qiq_fatal("out of memory");
    output->data = grown;
    output->capacity = capacity;
}

// The output as a new byte[]; frees the buffer.
static void *qiq_output_array(QiqOutput *output) {
    void *array = qiq_array_create((int64_t)output->length, 1, 0);
    if (output->length > 0) memcpy(QIQ_ARRAY_DATA(array), output->data, output->length);
    free(output->data);
    output->data = NULL;
    return array;
}

static void qiq_check_level(const char *function, int64_t level) {
    if (level < -1 || level > 9) {
        qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: the level must be -1 (the default, 6) or 0 to 9, found %lld", function,
                   (long long)level);
    }
}

static const unsigned char *qiq_input(const char *function, void *data, size_t *length) {
    if (data == NULL) qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: the data is null (declared without a value)", function);
    *length = (size_t)QIQ_ARRAY_LENGTH(data);
    return QIQ_ARRAY_DATA(data);
}

// Runs `stream` over all its input with `flush`, appending to `output`.
// Returns zlib's last result: Z_STREAM_END, or Z_OK/Z_BUF_ERROR once the
// input is used up.
static int qiq_run_deflate(z_stream *stream, int flush, QiqOutput *output) {
    int result;
    do {
        qiq_output_room(output, 16384);
        stream->next_out = output->data + output->length;
        stream->avail_out = (uInt)(output->capacity - output->length);
        result = deflate(stream, flush);
        output->length = output->capacity - stream->avail_out;
    } while (result == Z_OK && (stream->avail_in > 0 || stream->avail_out == 0));
    return result;
}

static void *qiq_compress(const char *function, void *data, int64_t level, int window_bits) {
    qiq_check_level(function, level);
    size_t length;
    const unsigned char *input = qiq_input(function, data, &length);
    z_stream stream = {0};
    if (deflateInit2(&stream, (int)level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK) qiq_fatal("out of memory");
    QiqOutput output = {0};
    stream.next_in = (unsigned char *)input;
    stream.avail_in = (uInt)length;
    int result = qiq_run_deflate(&stream, Z_FINISH, &output);
    deflateEnd(&stream);
    if (result != Z_STREAM_END) {
        free(output.data);
        qiq_throwf(QIQ_RUNTIME_EXCEPTION, "%s: compressing failed", function);
    }
    return qiq_output_array(&output);
}

// Inflates `input`, at most `max_length` bytes of it (0 for no limit). For
// gzip, one member after another, as `cat a.gz b.gz` makes, and as gzip
// reads.
static void *qiq_decompress(const char *function, void *data, int64_t max_length, int window_bits) {
    if (max_length < 0) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "%s: maxLength can't be negative", function);
    size_t length;
    const unsigned char *input = qiq_input(function, data, &length);
    z_stream stream = {0};
    if (inflateInit2(&stream, window_bits) != Z_OK) qiq_fatal("out of memory");
    QiqOutput output = {0};
    stream.next_in = (unsigned char *)input;
    stream.avail_in = (uInt)length;
    const char *problem = NULL;
    for (;;) {
        qiq_output_room(&output, 16384);
        stream.next_out = output.data + output.length;
        stream.avail_out = (uInt)(output.capacity - output.length);
        int result = inflate(&stream, Z_NO_FLUSH);
        output.length = output.capacity - stream.avail_out;
        if (max_length > 0 && output.length > (size_t)max_length) {
            problem = "the data decompresses to more than maxLength bytes";
            break;
        }
        if (result == Z_STREAM_END) {
            // Another gzip member may follow.
            if (window_bits == QIQ_GZIP && stream.avail_in >= 2 && stream.next_in[0] == 0x1f && stream.next_in[1] == 0x8b) {
                inflateReset(&stream);
                continue;
            }
            if (stream.avail_in > 0) problem = "there's more data after the end of the compressed data";
            break;
        }
        if (result == Z_OK) continue;
        if (result == Z_BUF_ERROR && stream.avail_in == 0) {
            problem = "the data ends partway through";
            break;
        }
        if (result == Z_MEM_ERROR) qiq_fatal("out of memory");
        problem = stream.msg != NULL ? stream.msg : "the data is corrupt";
        break;
    }
    char message[200];
    if (problem != NULL) {
        const char *kind = window_bits == QIQ_GZIP ? "gzip" : window_bits == QIQ_ZLIB ? "zlib" : "deflate";
        snprintf(message, sizeof message, "%s: this isn't %s data: %s", function, kind, problem);
        if (max_length > 0 && output.length > (size_t)max_length) {
            snprintf(message, sizeof message, "%s: the data decompresses to more than %lld bytes (maxLength)", function,
                     (long long)max_length);
        }
    }
    inflateEnd(&stream);
    if (problem != NULL) {
        free(output.data);
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, message);
    }
    return qiq_output_array(&output);
}

QIQ_GUARDED(void *, qiq_stdlib_gzencode, NULL, (void *data, int64_t level), (data, level)) {
    return qiq_compress("gzencode", data, level, QIQ_GZIP);
}

QIQ_GUARDED(void *, qiq_stdlib_gzdecode, NULL, (void *data, int64_t max_length), (data, max_length)) {
    return qiq_decompress("gzdecode", data, max_length, QIQ_GZIP);
}

QIQ_GUARDED(void *, qiq_stdlib_gzcompress, NULL, (void *data, int64_t level), (data, level)) {
    return qiq_compress("gzcompress", data, level, QIQ_ZLIB);
}

QIQ_GUARDED(void *, qiq_stdlib_gzuncompress, NULL, (void *data, int64_t max_length), (data, max_length)) {
    return qiq_decompress("gzuncompress", data, max_length, QIQ_ZLIB);
}

QIQ_GUARDED(void *, qiq_stdlib_gzdeflate, NULL, (void *data, int64_t level), (data, level)) {
    return qiq_compress("gzdeflate", data, level, QIQ_RAW);
}

QIQ_GUARDED(void *, qiq_stdlib_gzinflate, NULL, (void *data, int64_t max_length), (data, max_length)) {
    return qiq_decompress("gzinflate", data, max_length, QIQ_RAW);
}

// ---------------------------------------------------------------------------
// Streams, by handle: a table of zlib streams, each compressing or
// decompressing, as stdlib/compress.qiq's __deflate_* and __inflate_*
// functions use them.

typedef struct {
    z_stream stream;
    bool compressing;
} QiqZStream;

static QiqZStream **qiq_zstreams = NULL;
static int64_t qiq_zstream_count = 0;

static int64_t qiq_zstream_add(QiqZStream *stream) {
    for (int64_t index = 0; index < qiq_zstream_count; index++) {
        if (qiq_zstreams[index] == NULL) {
            qiq_zstreams[index] = stream;
            return index;
        }
    }
    QiqZStream **grown = realloc(qiq_zstreams, (size_t)(qiq_zstream_count + 16) * sizeof *grown);
    if (grown == NULL) qiq_fatal("out of memory");
    qiq_zstreams = grown;
    for (int64_t index = qiq_zstream_count; index < qiq_zstream_count + 16; index++) qiq_zstreams[index] = NULL;
    qiq_zstream_count += 16;
    qiq_zstreams[qiq_zstream_count - 16] = stream;
    return qiq_zstream_count - 16;
}

static QiqZStream *qiq_zstream(int64_t handle, bool compressing) {
    if (handle < 0 || handle >= qiq_zstream_count || qiq_zstreams[handle] == NULL
        || qiq_zstreams[handle]->compressing != compressing) {
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "the compression stream is closed");
    }
    return qiq_zstreams[handle];
}

// A stream that compresses raw deflate (`window_bits` 9 to 15, negated) or,
// with `format` 1 or 2, zlib or gzip.
QIQ_GUARDED(int64_t, qiq_stdlib___deflate_open, -1, (int64_t level, int64_t window_bits), (level, window_bits)) {
    qiq_check_level("__deflate_open", level);
    QiqZStream *stream = calloc(1, sizeof *stream);
    if (stream == NULL) qiq_fatal("out of memory");
    stream->compressing = true;
    // zlib doesn't do 8-bit raw windows; 9 bits covers what 8 asks for.
    int bits = (int)window_bits;
    if (bits == -8) bits = -9;
    if (deflateInit2(&stream->stream, (int)level, Z_DEFLATED, bits, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        free(stream);
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "__deflate_open: bad window size");
    }
    return qiq_zstream_add(stream);
}

QIQ_GUARDED(int64_t, qiq_stdlib___inflate_open, -1, (int64_t window_bits), (window_bits)) {
    QiqZStream *stream = calloc(1, sizeof *stream);
    if (stream == NULL) qiq_fatal("out of memory");
    stream->compressing = false;
    if (inflateInit2(&stream->stream, (int)window_bits) != Z_OK) {
        free(stream);
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, "__inflate_open: bad window size");
    }
    return qiq_zstream_add(stream);
}

// Compresses `data`, then flushes: 0 for none (more to come), 2 for a sync
// flush (everything so far, ending at a byte boundary with 00 00 FF FF), 4
// to finish. `reset` starts the next data with an empty window, as
// permessage-deflate's no_context_takeover asks.
QIQ_GUARDED(void *, qiq_stdlib___deflate_write, NULL, (int64_t handle, void *data, int64_t flush, bool reset),
            (handle, data, flush, reset)) {
    QiqZStream *stream = qiq_zstream(handle, true);
    size_t length;
    const unsigned char *input = qiq_input("__deflate_write", data, &length);
    QiqOutput output = {0};
    stream->stream.next_in = (unsigned char *)input;
    stream->stream.avail_in = (uInt)length;
    int result = qiq_run_deflate(&stream->stream, flush == 4 ? Z_FINISH : flush == 2 ? Z_SYNC_FLUSH : Z_NO_FLUSH, &output);
    if (result != Z_OK && result != Z_BUF_ERROR && result != Z_STREAM_END) {
        free(output.data);
        qiq_throw(QIQ_RUNTIME_EXCEPTION, "compressing failed");
    }
    if (reset) deflateReset(&stream->stream);
    return qiq_output_array(&output);
}

// Decompresses `data`, at most `max_length` bytes of output (0 for no
// limit). Returns what it decompressed; the end of a gzip or zlib stream
// leaves the rest of `data` unread. `reset` empties the window afterwards.
QIQ_GUARDED(void *, qiq_stdlib___inflate_write, NULL, (int64_t handle, void *data, int64_t max_length, bool reset),
            (handle, data, max_length, reset)) {
    QiqZStream *stream = qiq_zstream(handle, false);
    size_t length;
    const unsigned char *input = qiq_input("__inflate_write", data, &length);
    QiqOutput output = {0};
    stream->stream.next_in = (unsigned char *)input;
    stream->stream.avail_in = (uInt)length;
    const char *problem = NULL;
    for (;;) {
        qiq_output_room(&output, 16384);
        stream->stream.next_out = output.data + output.length;
        stream->stream.avail_out = (uInt)(output.capacity - output.length);
        int result = inflate(&stream->stream, Z_SYNC_FLUSH);
        output.length = output.capacity - stream->stream.avail_out;
        if (max_length > 0 && output.length > (size_t)max_length) {
            problem = "too large";
            break;
        }
        if (result == Z_STREAM_END) break;
        if (result == Z_BUF_ERROR || (result == Z_OK && stream->stream.avail_in == 0 && stream->stream.avail_out > 0)) break;
        if (result == Z_OK) continue;
        if (result == Z_MEM_ERROR) qiq_fatal("out of memory");
        problem = "corrupt";
        break;
    }
    if (reset) inflateReset(&stream->stream);
    if (problem != NULL) {
        free(output.data);
        qiq_throw(QIQ_INVALID_ARGUMENT_EXCEPTION, problem);
    }
    return qiq_output_array(&output);
}

QIQ_GUARDED_VOID(qiq_stdlib___zstream_close, (int64_t handle), (handle)) {
    if (handle < 0 || handle >= qiq_zstream_count || qiq_zstreams[handle] == NULL) return;
    QiqZStream *stream = qiq_zstreams[handle];
    if (stream->compressing) deflateEnd(&stream->stream);
    else inflateEnd(&stream->stream);
    free(stream);
    qiq_zstreams[handle] = NULL;
}

// ---------------------------------------------------------------------------
// Gzip files read a piece at a time, for the GzipReader class in
// stdlib/compress.qiq. A GzipReader holds a handle: an index into
// `qiq_gzip_files`. As for a File's, handles are never reused.

#define QIQ_GZIP_BUFFER 65536

typedef struct {
    char *path;            // for error messages
    FILE *file;            // NULL once closed
    z_stream stream;       // next_in and avail_in are what's left of `input`
    unsigned char *input;  // QIQ_GZIP_BUFFER bytes each
    unsigned char *output;
    size_t start, end;     // what's decompressed but not read: output[start..end)
    bool any;              // whether anything has decompressed, or a member ended
    bool ended;            // everything has decompressed
    // Why no more can be read, once it can't: an errno value, or what's
    // wrong with the data.
    int error;
    const char *problem;
} QiqGzipFile;

static QiqGzipFile **qiq_gzip_files = NULL;
static int64_t qiq_gzip_file_count = 0;

static QiqGzipFile *qiq_gzip_file(int64_t handle) {
    if (handle < 0 || handle >= qiq_gzip_file_count) qiq_throw(QIQ_IO_EXCEPTION, "invalid file handle");
    QiqGzipFile *reader = qiq_gzip_files[handle];
    if (reader->file == NULL) qiq_throwf(QIQ_IO_EXCEPTION, "%s is closed", reader->path);
    return reader;
}

QIQ_GUARDED(int64_t, qiq_stdlib___gzip_open, 0, (const char *path), (path)) {
    if (path == NULL) qiq_throw(QIQ_RUNTIME_EXCEPTION, "path is null");
    struct stat info;
    if (stat(path, &info) == 0 && S_ISDIR(info.st_mode)) qiq_throw_file_error(EISDIR, "open", path);
    FILE *file = fopen(path, "rb");
    if (file == NULL) qiq_throw_file_error(errno, "open", path);
    // Reads go straight into `input`.
    setvbuf(file, NULL, _IONBF, 0);
    QiqGzipFile *reader = calloc(1, sizeof *reader);
    QiqGzipFile **grown = realloc(qiq_gzip_files, (size_t)(qiq_gzip_file_count + 1) * sizeof *grown);
    if (reader == NULL || grown == NULL) qiq_fatal("out of memory");
    qiq_gzip_files = grown;
    reader->file = file;
    reader->path = strdup(path);
    reader->input = malloc(QIQ_GZIP_BUFFER);
    reader->output = malloc(QIQ_GZIP_BUFFER);
    if (reader->path == NULL || reader->input == NULL || reader->output == NULL
        || inflateInit2(&reader->stream, QIQ_GZIP) != Z_OK) {
        qiq_fatal("out of memory");
    }
    qiq_gzip_files[qiq_gzip_file_count] = reader;
    return qiq_gzip_file_count++;
}

// Reads more of the file into `input`, after what's left there. False at
// the end of the file, and after an error, which it keeps.
static bool qiq_gzip_more_input(QiqGzipFile *reader) {
    z_stream *stream = &reader->stream;
    if (stream->avail_in > 0) memmove(reader->input, stream->next_in, stream->avail_in);
    stream->next_in = reader->input;
    size_t read = fread(reader->input + stream->avail_in, 1, QIQ_GZIP_BUFFER - stream->avail_in, reader->file);
    if (read == 0 && ferror(reader->file)) reader->error = errno;
    stream->avail_in += (uInt)read;
    return read > 0;
}

// Makes sure there's something in `output` to read. False when there isn't:
// the data has ended, or can't be read (`error` or `problem` says why).
static bool qiq_gzip_fill(QiqGzipFile *reader) {
    z_stream *stream = &reader->stream;
    while (reader->start == reader->end) {
        if (reader->ended || reader->error != 0 || reader->problem != NULL) return false;
        if (stream->avail_in == 0 && !qiq_gzip_more_input(reader)) {
            if (reader->error == 0) reader->problem = "the data ends partway through";
            return false;
        }
        stream->next_out = reader->output;
        stream->avail_out = QIQ_GZIP_BUFFER;
        int result = inflate(stream, Z_NO_FLUSH);
        reader->start = 0;
        reader->end = QIQ_GZIP_BUFFER - stream->avail_out;
        if (reader->end > 0) reader->any = true;
        if (result == Z_STREAM_END) {
            // Another member may follow, as in what `cat a.gz b.gz` makes.
            reader->any = true;
            while (stream->avail_in < 2 && qiq_gzip_more_input(reader)) {}
            if (reader->error != 0) continue;
            if (stream->avail_in >= 2 && stream->next_in[0] == 0x1f && stream->next_in[1] == 0x8b) {
                inflateReset(stream);
            } else if (stream->avail_in > 0) {
                reader->problem = "there's more data after the end of the compressed data";
            } else {
                reader->ended = true;
            }
        } else if (result == Z_MEM_ERROR) {
            qiq_fatal("out of memory");
        } else if (result != Z_OK && result != Z_BUF_ERROR) {
            reader->problem = stream->msg != NULL ? stream->msg : "the data is corrupt";
        }
    }
    return true;
}

// Throws what stopped qiq_gzip_fill, unless it was the end of the data.
static void qiq_gzip_check(QiqGzipFile *reader) {
    if (reader->error != 0) qiq_throw_file_error(reader->error, "read", reader->path);
    if (reader->problem == NULL) return;
    qiq_throwf(QIQ_IO_EXCEPTION, reader->any ? "%s: the gzip data is damaged: %s" : "%s: this isn't gzip data: %s",
               reader->path, reader->problem);
}

// Up to `length` bytes, and none at the end. What comes before damaged data
// is returned; the read after it throws.
QIQ_GUARDED(void *, qiq_stdlib___gzip_read, NULL, (int64_t handle, int64_t length), (handle, length)) {
    QiqGzipFile *reader = qiq_gzip_file(handle);
    if (length < 0) qiq_throwf(QIQ_INVALID_ARGUMENT_EXCEPTION, "read length must not be negative, found %lld", (long long)length);
    QiqOutput bytes = {0};
    while (bytes.length < (size_t)length && qiq_gzip_fill(reader)) {
        size_t part = reader->end - reader->start;
        if (part > (size_t)length - bytes.length) part = (size_t)length - bytes.length;
        qiq_output_room(&bytes, part);
        memcpy(bytes.data + bytes.length, reader->output + reader->start, part);
        bytes.length += part;
        reader->start += part;
    }
    if (bytes.length == 0 && length > 0) qiq_gzip_check(reader);
    return qiq_output_array(&bytes);
}

// The next line without its line ending, or null at the end. A line that
// damaged data cuts short isn't returned: it throws.
QIQ_GUARDED(char *, qiq_stdlib___gzip_read_line, NULL, (int64_t handle), (handle)) {
    QiqGzipFile *reader = qiq_gzip_file(handle);
    QiqOutput line = {0};   // the parts of a line that crosses buffers
    const unsigned char *text = NULL;
    size_t length = 0;
    while (text == NULL) {
        if (!qiq_gzip_fill(reader)) {
            if (reader->error != 0 || reader->problem != NULL) {
                free(line.data);
                qiq_gzip_check(reader);
            }
            if (line.length == 0) return NULL;
            text = line.data;
            length = line.length;
            break;
        }
        const unsigned char *from = reader->output + reader->start;
        const unsigned char *found = memchr(from, '\n', reader->end - reader->start);
        size_t part = found != NULL ? (size_t)(found - from) : reader->end - reader->start;
        reader->start += part + (found != NULL);
        if (found != NULL && line.data == NULL) {
            text = from;
            length = part;
            break;
        }
        qiq_output_room(&line, part);
        memcpy(line.data + line.length, from, part);
        line.length += part;
        if (found != NULL) {
            text = line.data;
            length = line.length;
        }
    }
    if (length > 0 && text[length - 1] == '\r') length--;
    for (size_t index = 0; index < length;) {
        size_t width = text[index] == 0 ? 0 : qiq_utf8_sequence(text + index, length - index);
        if (width == 0) {
            free(line.data);
            qiq_throwf(QIQ_INVALID_UTF8_EXCEPTION, "%s contains a line that isn't valid UTF-8 text", reader->path);
        }
        index += width;
    }
    char *result = qiq_string_from((const char *)text, length);
    free(line.data);
    return result;
}

// Whether everything has been read. False before damaged data, so that the
// next read throws rather than a loop ending early.
QIQ_GUARDED(bool, qiq_stdlib___gzip_eof, false, (int64_t handle), (handle)) {
    QiqGzipFile *reader = qiq_gzip_file(handle);
    return !qiq_gzip_fill(reader) && reader->error == 0 && reader->problem == NULL;
}

// Closing twice does nothing, so close() is safe in `finally`.
QIQ_GUARDED_VOID(qiq_stdlib___gzip_close, (int64_t handle), (handle)) {
    if (handle < 0 || handle >= qiq_gzip_file_count) qiq_throw(QIQ_IO_EXCEPTION, "invalid file handle");
    QiqGzipFile *reader = qiq_gzip_files[handle];
    if (reader->file == NULL) return;
    fclose(reader->file);
    reader->file = NULL;
    inflateEnd(&reader->stream);
    free(reader->input);
    free(reader->output);
}
