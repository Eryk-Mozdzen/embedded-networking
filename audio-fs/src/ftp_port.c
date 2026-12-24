#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <ff.h>
#include <lwip/def.h>
#include <lwip/ftp.h>

#include "ftp_port.h"

#if FF_LFN_UNICODE != 0
#error "The FTP filesystem adapter requires FF_LFN_UNICODE == 0"
#endif

#define FTP_PORT_PATH_SIZE (LWIP_FTP_PATH_MAX + 16U)

static int
make_fs_path(const ftp_port_t *adapter, const char *path, TCHAR *result, size_t result_size) {
    int length;

    if((adapter == NULL) || (adapter->volume == NULL) || (path == NULL)) {
        return 0;
    }

    length = snprintf(result, result_size, "%s:%s", adapter->volume, path);
    return (length >= 0) && ((size_t)length < result_size);
}

static int ftp_port_open(void *context, const char *path, const char *mode, void **file) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    TCHAR fatfs_path[FTP_PORT_PATH_SIZE];
    BYTE flags;
    unsigned int i;

    if((adapter == NULL) || (file == NULL) ||
       !make_fs_path(adapter, path, fatfs_path, sizeof(fatfs_path))) {
        return -1;
    }

    if(strcmp(mode, "r") == 0) {
        flags = FA_READ;
    } else if(strcmp(mode, "w") == 0) {
        flags = FA_WRITE | FA_CREATE_ALWAYS;
    } else if(strcmp(mode, "a") == 0) {
        flags = FA_WRITE | FA_OPEN_APPEND;
    } else {
        return -1;
    }

    for(i = 0; i < FTP_PORT_MAX_OPEN_FILES; ++i) {
        ftp_port_file_t *slot = &adapter->files[i];
        if(!slot->in_use) {
            FRESULT result = f_open(&slot->handle, fatfs_path, flags);
            if(result != FR_OK) {
                return (int)result;
            }
            slot->in_use = 1;
            *file = &slot->handle;
            return 0;
        }
    }

    return -1;
}

static int
ftp_port_read(void *context, void *file, void *buffer, size_t capacity, size_t *read_count) {
    UINT bytes_to_read;
    UINT bytes_read = 0;
    FRESULT result;

    LWIP_UNUSED_ARG(context);
    if((file == NULL) || (read_count == NULL)) {
        return -1;
    }

    bytes_to_read = (capacity > UINT_MAX) ? UINT_MAX : (UINT)capacity;
    result = f_read((FIL *)file, buffer, bytes_to_read, &bytes_read);
    *read_count = bytes_read;
    return (result == FR_OK) ? 0 : (int)result;
}

static int
ftp_port_write(void *context, void *file, const void *buffer, size_t length, size_t *written_count) {
    UINT bytes_to_write;
    UINT bytes_written = 0;
    FRESULT result;

    LWIP_UNUSED_ARG(context);
    if((file == NULL) || (written_count == NULL)) {
        return -1;
    }

    bytes_to_write = (length > UINT_MAX) ? UINT_MAX : (UINT)length;
    result = f_write((FIL *)file, buffer, bytes_to_write, &bytes_written);
    *written_count = bytes_written;
    return (result == FR_OK) ? 0 : (int)result;
}

static int ftp_port_seek(void *context, void *file, uint32_t offset) {
    FRESULT result;

    LWIP_UNUSED_ARG(context);
    if(file == NULL) {
        return -1;
    }
    result = f_lseek((FIL *)file, (FSIZE_t)offset);
    return (result == FR_OK) ? 0 : (int)result;
}

static int ftp_port_close(void *context, void *file) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    unsigned int i;
    FRESULT result;

    if((adapter == NULL) || (file == NULL)) {
        return -1;
    }

    result = f_close((FIL *)file);
    for(i = 0; i < FTP_PORT_MAX_OPEN_FILES; ++i) {
        if(&adapter->files[i].handle == file) {
            adapter->files[i].in_use = 0;
            break;
        }
    }
    return (result == FR_OK) ? 0 : (int)result;
}

static int ftp_port_stat(void *context, const char *path, uint32_t *size, int *is_directory) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    TCHAR fatfs_path[FTP_PORT_PATH_SIZE];
    FILINFO info;
    FRESULT result;

    if((size == NULL) || (is_directory == NULL) ||
       !make_fs_path(adapter, path, fatfs_path, sizeof(fatfs_path))) {
        return -1;
    }

    if(strcmp(path, "/") == 0) {
        DIR root;
        result = f_opendir(&root, fatfs_path);
        if(result != FR_OK) {
            return (int)result;
        }
        result = f_closedir(&root);
        if(result != FR_OK) {
            return (int)result;
        }
        *size = 0;
        *is_directory = 1;
        return 0;
    }

    result = f_stat(fatfs_path, &info);
    if(result != FR_OK) {
        return (int)result;
    }
    *size = (info.fsize > UINT32_MAX) ? UINT32_MAX : (uint32_t)info.fsize;
    *is_directory = ((info.fattrib & AM_DIR) != 0);
    return 0;
}

static int ftp_port_mkdir(void *context, const char *path) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    TCHAR fatfs_path[FTP_PORT_PATH_SIZE];
    FRESULT result;

    if(!make_fs_path(adapter, path, fatfs_path, sizeof(fatfs_path))) {
        return -1;
    }
    result = f_mkdir(fatfs_path);
    return (result == FR_OK) ? 0 : (int)result;
}

static int ftp_port_remove(void *context, const char *path) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    TCHAR fatfs_path[FTP_PORT_PATH_SIZE];
    FRESULT result;

    if(!make_fs_path(adapter, path, fatfs_path, sizeof(fatfs_path))) {
        return -1;
    }
    result = f_unlink(fatfs_path);
    return (result == FR_OK) ? 0 : (int)result;
}

static int ftp_port_rename(void *context, const char *old_path, const char *new_path) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    TCHAR old_fatfs_path[FTP_PORT_PATH_SIZE];
    TCHAR new_fatfs_path[FTP_PORT_PATH_SIZE];
    FRESULT result;

    if(!make_fs_path(adapter, old_path, old_fatfs_path, sizeof(old_fatfs_path)) ||
       !make_fs_path(adapter, new_path, new_fatfs_path, sizeof(new_fatfs_path))) {
        return -1;
    }
    result = f_rename(old_fatfs_path, new_fatfs_path);
    return (result == FR_OK) ? 0 : (int)result;
}

static int ftp_port_opendir(void *context, const char *path, void **directory) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    TCHAR fatfs_path[FTP_PORT_PATH_SIZE];
    unsigned int i;

    if((adapter == NULL) || (directory == NULL) ||
       !make_fs_path(adapter, path, fatfs_path, sizeof(fatfs_path))) {
        return -1;
    }

    for(i = 0; i < FTP_PORT_MAX_OPEN_DIRS; ++i) {
        ftp_port_dir_t *slot = &adapter->dirs[i];
        if(!slot->in_use) {
            FRESULT result = f_opendir(&slot->handle, fatfs_path);
            if(result != FR_OK) {
                return (int)result;
            }
            slot->in_use = 1;
            *directory = &slot->handle;
            return 0;
        }
    }

    return -1;
}

static int ftp_port_readdir(void *context,
                          void *directory,
                          char *name,
                          size_t name_capacity,
                          uint32_t *size,
                          int *is_directory) {
    FILINFO info;
    FRESULT result;
    size_t name_length;

    LWIP_UNUSED_ARG(context);
    if((directory == NULL) || (name == NULL) || (name_capacity == 0) || (size == NULL) ||
       (is_directory == NULL)) {
        return -1;
    }

    result = f_readdir((DIR *)directory, &info);
    if(result != FR_OK) {
        return -(int)result;
    }
    if(info.fname[0] == '\0') {
        return 0;
    }

    name_length = strlen(info.fname);
    if(name_length >= name_capacity) {
        return -1;
    }
    memcpy(name, info.fname, name_length + 1U);
    *size = (info.fsize > UINT32_MAX) ? UINT32_MAX : (uint32_t)info.fsize;
    *is_directory = ((info.fattrib & AM_DIR) != 0);
    return 1;
}

static int ftp_port_closedir(void *context, void *directory) {
    ftp_port_t *adapter = (ftp_port_t *)context;
    unsigned int i;
    FRESULT result;

    if((adapter == NULL) || (directory == NULL)) {
        return -1;
    }

    result = f_closedir((DIR *)directory);
    for(i = 0; i < FTP_PORT_MAX_OPEN_DIRS; ++i) {
        if(&adapter->dirs[i].handle == directory) {
            adapter->dirs[i].in_use = 0;
            break;
        }
    }
    return (result == FR_OK) ? 0 : (int)result;
}

void ftp_port_init(ftp_port_t *adapter, ftp_fs_ops_t *filesystem, const char *volume) {
    memset(adapter, 0, sizeof(*adapter));
    adapter->volume = volume;
    filesystem->context = adapter;
    filesystem->open = ftp_port_open;
    filesystem->read = ftp_port_read;
    filesystem->write = ftp_port_write;
    filesystem->seek = ftp_port_seek;
    filesystem->close = ftp_port_close;
    filesystem->stat = ftp_port_stat;
    filesystem->mkdir = ftp_port_mkdir;
    filesystem->remove = ftp_port_remove;
    filesystem->rename = ftp_port_rename;
    filesystem->opendir = ftp_port_opendir;
    filesystem->readdir = ftp_port_readdir;
    filesystem->closedir = ftp_port_closedir;
}
