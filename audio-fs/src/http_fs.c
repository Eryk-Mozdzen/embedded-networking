#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <ff.h>
#include <lwip/apps/fs.h>

#include "audio.h"

extern const char _binary_index_html_start[];
extern const char _binary_index_html_size[];

typedef struct {
    FIL file;
    const char *data;
    int is_embedded;
    char *listing;
    size_t listing_capacity;
    char state[64];
} http_file_t;

static int listing_reserve(http_file_t *handle, size_t needed) {
    size_t capacity = handle->listing_capacity ? handle->listing_capacity : 512U;
    char *listing;
    while(capacity < needed) {
        if(capacity > (SIZE_MAX / 2U)) {
            return 0;
        }
        capacity *= 2U;
    }
    if(capacity == handle->listing_capacity) {
        return 1;
    }
    listing = realloc(handle->listing, capacity);
    if(listing == NULL) {
        return 0;
    }
    handle->listing = listing;
    handle->listing_capacity = capacity;
    return 1;
}

static int json_append(char *out, size_t capacity, size_t *used, const char *value) {
    size_t i;
    if(*used >= capacity) {
        return 0;
    }
    out[(*used)++] = '"';
    for(i = 0; value[i] != '\0'; ++i) {
        unsigned char c = (unsigned char)value[i];
        if((c == '"') || (c == '\\')) {
            if(*used + 2U >= capacity) {
                return 0;
            }
            out[(*used)++] = '\\';
            out[(*used)++] = (char)c;
        } else if(c >= 0x20) {
            if(*used + 1U >= capacity) {
                return 0;
            }
            out[(*used)++] = (char)c;
        }
    }
    if(*used + 1U >= capacity) {
        return 0;
    }
    out[(*used)++] = '"';
    out[*used] = '\0';
    return 1;
}

static int make_root_listing(http_file_t *handle) {
    DIR dir;
    FILINFO info;
    size_t used = 0;
    char metadata[80];
    FRESULT result = f_opendir(&dir, "SD:/");
    if(result != FR_OK) {
        return 0;
    }
    if(!listing_reserve(handle, 2U)) {
        f_closedir(&dir);
        return 0;
    }
    handle->listing[used++] = '[';
    while(1) {
        size_t entry_start;
        size_t name_length;
        size_t needed;
        result = f_readdir(&dir, &info);
        if((result != FR_OK) || (info.fname[0] == '\0')) {
            break;
        }
        if(info.fname[0] == '.') {
            continue;
        }
        name_length = strlen(info.fname);
        entry_start = used;
        needed = used + (used > 1U ? 1U : 0U) + 8U + (2U * name_length) + 2U + sizeof(metadata);
        if(!listing_reserve(handle, needed)) {
            break;
        }
        if(used > 1U) {
            handle->listing[used++] = ',';
        }
        memcpy(handle->listing + used, "{\"path\":", 8);
        used += 8;
        if(!json_append(handle->listing, handle->listing_capacity, &used, info.fname)) {
            used = entry_start;
            break;
        }
        const int length =
            snprintf(metadata, sizeof(metadata), ",\"size\":%lu,\"directory\":%s}",
                     (unsigned long)info.fsize, (info.fattrib & AM_DIR) ? "true" : "false");
        if((length < 0) || ((size_t)length >= sizeof(metadata))) {
            used = entry_start;
            break;
        }
        memcpy(handle->listing + used, metadata, (size_t)length);
        used += (size_t)length;
    }
    f_closedir(&dir);
    if(result != FR_OK && result != FR_NO_FILE) {
        return 0;
    }
    if(!listing_reserve(handle, used + 2U)) {
        return 0;
    }
    handle->listing[used++] = ']';
    handle->listing[used] = '\0';
    handle->data = handle->listing;
    handle->is_embedded = 1;
    return 1;
}

static int make_sd_path(const char *uri, char *path, size_t capacity) {
    size_t i;
    int count;
    const char *relative;

    if((strncmp(uri, "/fs/", 4) != 0) || (uri[4] == '\0')) {
        return 0;
    }
    relative = uri + 4;
    for(i = 0; relative[i] != '\0'; ++i) {
        if((relative[i] == ':') || (relative[i] == '\\') ||
           ((relative[i] == '.') && ((i == 0) || (relative[i - 1] == '/')) &&
            ((relative[i + 1] == '/') || (relative[i + 1] == '\0')))) {
            return 0;
        }
    }
    count = snprintf(path, capacity, "SD:/%s", relative);
    return (count > 0) && ((size_t)count < capacity);
}

int fs_open_custom(struct fs_file *file, const char *name) {
    uintptr_t size;
    http_file_t *handle;
    char path[FF_MAX_LFN + 16U];
    FRESULT result;

    if((file == NULL) || (name == NULL)) {
        return 0;
    }
    handle = calloc(1, sizeof(*handle));
    if(handle == NULL) {
        return 0;
    }

    if(strcmp(name, "/api/ok") == 0) {
        handle->data = "ok";
        handle->is_embedded = 1;
        file->data = handle->data;
        file->len = 2;
    } else if(strcmp(name, "/api/state.json") == 0) {
        const audio_ctrl_state_t speaker_state = audio_ctrl_play_state();
        const audio_ctrl_state_t microphone_state = audio_ctrl_record_state();
        const char *speaker = (speaker_state == AUDIO_CTRL_STATE_FILE)  ? "file"
                              : (speaker_state == AUDIO_CTRL_STATE_RTP) ? "rtp"
                                                                        : "idle";
        const char *microphone = (microphone_state == AUDIO_CTRL_STATE_FILE)  ? "file"
                                 : (microphone_state == AUDIO_CTRL_STATE_RTP) ? "rtp"
                                                                              : "idle";
        const int length =
            snprintf(handle->state, sizeof(handle->state),
                     "{\"speaker\":\"%s\",\"microphone\":\"%s\"}", speaker, microphone);
        if((length < 0) || ((size_t)length >= sizeof(handle->state))) {
            free(handle);
            return 0;
        }
        handle->data = handle->state;
        handle->is_embedded = 1;
        file->data = handle->data;
        file->len = length;
    } else if(strcmp(name, "/api/files.json") == 0) {
        if(!make_root_listing(handle)) {
            free(handle->listing);
            free(handle);
            return 0;
        }
        file->data = handle->data;
        file->len = (int)strlen(handle->data);
    } else if((strcmp(name, "/") == 0) || (strcmp(name, "/index.html") == 0)) {
        size = (uintptr_t)_binary_index_html_size;
        if(size > INT_MAX) {
            free(handle);
            return 0;
        }
        handle->data = _binary_index_html_start;
        handle->is_embedded = 1;
        file->data = handle->data;
        file->len = (int)size;
    } else {
        if(!make_sd_path(name, path, sizeof(path))) {
            free(handle);
            return 0;
        }
        result = f_open(&handle->file, path, FA_READ | FA_OPEN_EXISTING);
        if(result != FR_OK) {
            free(handle);
            return 0;
        }
        if(f_size(&handle->file) > INT_MAX) {
            f_close(&handle->file);
            free(handle);
            return 0;
        }
        file->data = NULL;
        file->len = (int)f_size(&handle->file);
    }

    file->index = handle->is_embedded ? file->len : 0;
    if(handle->is_embedded) {
        file->data = handle->data;
    } else {
        file->data = NULL;
    }
    file->flags = 0;
    file->pextension = (fs_file_extension *)handle;
    return 1;
}

void fs_close_custom(struct fs_file *file) {
    http_file_t *handle;

    if((file == NULL) || (file->pextension == NULL)) {
        return;
    }
    handle = (http_file_t *)file->pextension;
    if(!handle->is_embedded) {
        f_close(&handle->file);
    }
    free(handle->listing);
    free(handle);
    file->pextension = NULL;
}

int fs_read_custom(struct fs_file *file, char *buffer, int count) {
    http_file_t *handle;
    UINT bytes_read = 0;
    int remaining;

    if((file == NULL) || (buffer == NULL) || (count <= 0) || (file->pextension == NULL)) {
        return FS_READ_EOF;
    }
    remaining = file->len - file->index;
    if(remaining <= 0) {
        return FS_READ_EOF;
    }
    if(count > remaining) {
        count = remaining;
    }
    handle = (http_file_t *)file->pextension;
    if(handle->is_embedded) {
        memcpy(buffer, handle->data + file->index, (size_t)count);
        bytes_read = (UINT)count;
    } else if(f_read(&handle->file, buffer, (UINT)count, &bytes_read) != FR_OK) {
        return FS_READ_EOF;
    }
    file->index += (int)bytes_read;
    return (int)bytes_read;
}
