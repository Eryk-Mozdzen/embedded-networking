#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>
#include <lwip/apps/httpd.h>
#include <lwip/def.h>

#include "audio.h"

#define HTTP_API_PATH_SIZE (FF_MAX_LFN + 16U)
#define HTTP_API_CHUNK     512U

typedef enum {
    POST_NONE,
    POST_UPLOAD,
    POST_DONE,
} post_kind_t;

static struct {
    void *connection;
    FIL file;
    post_kind_t kind;
    int active;
    int failed;
} post_state;

static int decode_component(const char *src, char *dst, size_t capacity) {
    size_t out = 0;
    while(*src != '\0' && *src != '&') {
        unsigned char c = (unsigned char)*src++;
        if(c == '+') {
            c = ' ';
        } else if(c == '%') {
            int hi, lo;
            if((!isxdigit((unsigned char)src[0])) || (!isxdigit((unsigned char)src[1]))) {
                return 0;
            }
            hi = isdigit((unsigned char)src[0]) ? src[0] - '0'
                                                : (tolower((unsigned char)src[0]) - 'a' + 10);
            lo = isdigit((unsigned char)src[1]) ? src[1] - '0'
                                                : (tolower((unsigned char)src[1]) - 'a' + 10);
            c = (unsigned char)((hi << 4) | lo);
            src += 2;
        }
        if((c == '\0') || (c < 0x20) || (c == 0x7f) || (out + 1U >= capacity)) {
            return 0;
        }
        dst[out++] = (char)c;
    }
    dst[out] = '\0';
    return out > 0;
}

static int query_value(const char *uri, const char *key, char *out, size_t capacity) {
    const char *cursor = strchr(uri, '?');
    size_t key_len = strlen(key);
    if(cursor == NULL) {
        return 0;
    }
    ++cursor;
    while(*cursor != '\0') {
        const char *equal = strchr(cursor, '=');
        const char *end = strchr(cursor, '&');
        if(end == NULL) {
            end = cursor + strlen(cursor);
        }
        if((equal != NULL) && (equal < end) && ((size_t)(equal - cursor) == key_len) &&
           (memcmp(cursor, key, key_len) == 0)) {
            char encoded[HTTP_API_PATH_SIZE * 3U];
            size_t value_len = (size_t)(end - equal - 1);
            if(value_len >= sizeof(encoded)) {
                return 0;
            }
            memcpy(encoded, equal + 1, value_len);
            encoded[value_len] = '\0';
            return decode_component(encoded, out, capacity);
        }
        cursor = (*end == '&') ? end + 1 : end;
    }
    return 0;
}

static int make_path(const char *relative, char *path, size_t capacity) {
    size_t i;
    int n;
    if((relative == NULL) || (relative[0] == '\0') || (relative[0] == '/') ||
       (strstr(relative, "//") != NULL)) {
        return 0;
    }
    for(i = 0; relative[i] != '\0'; ++i) {
        if((relative[i] == ':') || (relative[i] == '\\') || (relative[i] < 0x20) ||
           ((relative[i] == '.') && ((i == 0) || (relative[i - 1] == '/')) &&
            ((relative[i + 1] == '/') || (relative[i + 1] == '\0')))) {
            return 0;
        }
    }
    n = snprintf(path, capacity, "SD:/%s", relative);
    return (n > 0) && ((size_t)n < capacity);
}

static int parse_ipv4(const char *text, uint8_t address[4]) {
    size_t i;
    const char *cursor = text;
    for(i = 0; i < 4U; ++i) {
        unsigned int value = 0;
        unsigned int digits = 0;
        while((*cursor >= '0') && (*cursor <= '9')) {
            value = (value * 10U) + (unsigned int)(*cursor - '0');
            if((value > 255U) || (++digits > 3U)) {
                return 0;
            }
            ++cursor;
        }
        if(digits == 0U) {
            return 0;
        }
        address[i] = (uint8_t)value;
        if(i < 3U) {
            if(*cursor != '.') {
                return 0;
            }
            ++cursor;
        }
    }
    return *cursor == '\0';
}

static int parse_port(const char *text, uint16_t *port) {
    unsigned int value = 0;
    unsigned int digits = 0;
    while((*text >= '0') && (*text <= '9')) {
        value = (value * 10U) + (unsigned int)(*text - '0');
        if((value > 65535U) || (++digits > 5U)) {
            return 0;
        }
        ++text;
    }
    if((digits == 0U) || (*text != '\0') || (value == 0U)) {
        return 0;
    }
    *port = (uint16_t)value;
    return 1;
}

static err_t apply_mutation(const char *uri) {
    char first[HTTP_API_PATH_SIZE];
    char second[HTTP_API_PATH_SIZE];
    char first_path[HTTP_API_PATH_SIZE];
    char second_path[HTTP_API_PATH_SIZE];
    FRESULT result;

    if(strncmp(uri, "/api/file-delete?", sizeof("/api/file-delete?") - 1) == 0) {
        if(!query_value(uri, "path", first, sizeof(first)) ||
           !make_path(first, first_path, sizeof(first_path))) {
            return ERR_ARG;
        }
        result = f_unlink(first_path);
        return (result == FR_OK) ? ERR_OK : ERR_VAL;
    }
    if(strncmp(uri, "/api/file-rename?", sizeof("/api/file-rename?") - 1) == 0) {
        if(!query_value(uri, "from", first, sizeof(first)) ||
           !query_value(uri, "to", second, sizeof(second)) ||
           !make_path(first, first_path, sizeof(first_path)) ||
           !make_path(second, second_path, sizeof(second_path))) {
            return ERR_ARG;
        }
        result = f_rename(first_path, second_path);
        return (result == FR_OK) ? ERR_OK : ERR_VAL;
    }
    return ERR_ARG;
}

static err_t apply_audio_command(const char *uri) {
    char relative[HTTP_API_PATH_SIZE];
    char path[HTTP_API_PATH_SIZE];
    char format[8];
    char ip_text[16];
    char port_text[6];
    uint8_t address[4];
    uint16_t port;

    if(strncmp(uri, "/api/speaker-file?", sizeof("/api/speaker-file?") - 1) == 0) {
        if(!query_value(uri, "path", relative, sizeof(relative)) ||
           !make_path(relative, path, sizeof(path))) {
            return ERR_ARG;
        }
        return audio_ctrl_play_start(path) ? ERR_OK : ERR_VAL;
    }
    if(strcmp(uri, "/api/speaker-stop") == 0) {
        audio_ctrl_play_stop();
        return ERR_OK;
    }
    if(strcmp(uri, "/api/speaker-stream") == 0) {
        return audio_ctrl_play_stream_start() ? ERR_OK : ERR_VAL;
    }
    if(strncmp(uri, "/api/microphone-file?", sizeof("/api/microphone-file?") - 1) == 0) {
        if(!query_value(uri, "type", format, sizeof(format)) ||
           !query_value(uri, "path", relative, sizeof(relative)) ||
           !make_path(relative, path, sizeof(path))) {
            return ERR_ARG;
        }
        return audio_ctrl_record_start(format, path) ? ERR_OK : ERR_VAL;
    }
    if(strncmp(uri, "/api/microphone-stream?", sizeof("/api/microphone-stream?") - 1) == 0) {
        if(!query_value(uri, "ip", ip_text, sizeof(ip_text)) ||
           !query_value(uri, "port", port_text, sizeof(port_text)) ||
           !parse_ipv4(ip_text, address) || !parse_port(port_text, &port)) {
            return ERR_ARG;
        }
        return audio_ctrl_record_stream_start(address[0], address[1], address[2], address[3], port)
                   ? ERR_OK
                   : ERR_VAL;
    }
    if(strcmp(uri, "/api/microphone-stop") == 0) {
        audio_ctrl_record_stop();
        return ERR_OK;
    }
    return ERR_ARG;
}

err_t httpd_post_begin(void *connection,
                       const char *uri,
                       const char *http_request,
                       u16_t http_request_len,
                       int content_len,
                       char *response_uri,
                       u16_t response_uri_len,
                       u8_t *post_auto_wnd) {
    char relative[HTTP_API_PATH_SIZE];
    char path[HTTP_API_PATH_SIZE];
    FRESULT result;

    LWIP_UNUSED_ARG(http_request);
    LWIP_UNUSED_ARG(http_request_len);
    if((uri == NULL) || (response_uri == NULL) || (response_uri_len == 0) ||
       (post_auto_wnd == NULL) || (content_len < 0) || post_state.active) {
        return ERR_ARG;
    }
    *post_auto_wnd = 1;

    if(strncmp(uri, "/api/file-upload?", sizeof("/api/file-upload?") - 1) == 0) {
        if((content_len <= 0) || !query_value(uri, "path", relative, sizeof(relative)) ||
           !make_path(relative, path, sizeof(path))) {
            return ERR_ARG;
        }
        result = f_open(&post_state.file, path, FA_WRITE | FA_CREATE_ALWAYS);
        if(result != FR_OK) {
            return ERR_VAL;
        }
        post_state.kind = POST_UPLOAD;
    } else if((strncmp(uri, "/api/file-delete?", sizeof("/api/file-delete?") - 1) == 0) ||
              (strncmp(uri, "/api/file-rename?", sizeof("/api/file-rename?") - 1) == 0)) {
        if(content_len != 0) {
            return ERR_ARG;
        }
        if(apply_mutation(uri) != ERR_OK) {
            return ERR_VAL;
        }
        post_state.kind = POST_DONE;
    } else if((strncmp(uri, "/api/speaker-file?", sizeof("/api/speaker-file?") - 1) == 0) ||
              (strcmp(uri, "/api/speaker-stream") == 0) ||
              (strcmp(uri, "/api/speaker-stop") == 0) ||
              (strncmp(uri, "/api/microphone-stream?", sizeof("/api/microphone-stream?") - 1) ==
               0) ||
              (strncmp(uri, "/api/microphone-file?", sizeof("/api/microphone-file?") - 1) == 0) ||
              (strcmp(uri, "/api/microphone-stop") == 0)) {
        if(content_len != 0) {
            return ERR_ARG;
        }
        if(apply_audio_command(uri) != ERR_OK) {
            return ERR_VAL;
        }
        post_state.kind = POST_DONE;
    } else {
        return ERR_ARG;
    }

    post_state.connection = connection;
    post_state.active = 1;
    post_state.failed = 0;
    response_uri[0] = '\0';
    return ERR_OK;
}

err_t httpd_post_receive_data(void *connection, struct pbuf *p) {
    struct pbuf *part;
    u8_t buffer[HTTP_API_CHUNK];
    err_t result = ERR_OK;

    if((!post_state.active) || (post_state.connection != connection) ||
       (post_state.kind != POST_UPLOAD) || (p == NULL)) {
        if(p != NULL) {
            pbuf_free(p);
        }
        return ERR_ARG;
    }
    for(part = p; part != NULL && result == ERR_OK; part = part->next) {
        u16_t offset = 0;
        while(offset < part->len) {
            UINT written = 0;
            u16_t count = (u16_t)LWIP_MIN((u16_t)sizeof(buffer), (u16_t)(part->len - offset));
            if((pbuf_copy_partial(part, buffer, count, offset) != count) ||
               (f_write(&post_state.file, buffer, count, &written) != FR_OK) ||
               (written != count)) {
                post_state.failed = 1;
                result = ERR_VAL;
                break;
            }
            offset = (u16_t)(offset + count);
        }
    }
    pbuf_free(p);
    return result;
}

void httpd_post_finished(void *connection, char *response_uri, u16_t response_uri_len) {
    if((post_state.active) && (post_state.connection == connection)) {
        if(post_state.kind == POST_UPLOAD) {
            if(f_close(&post_state.file) != FR_OK) {
                post_state.failed = 1;
            }
        }
        if(!post_state.failed && (response_uri != NULL) && (response_uri_len > sizeof("/api/ok"))) {
            memcpy(response_uri, "/api/ok", sizeof("/api/ok"));
        }
        memset(&post_state, 0, sizeof(post_state));
    }
}
