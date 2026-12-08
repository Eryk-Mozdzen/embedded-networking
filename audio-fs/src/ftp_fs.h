#ifndef FTP_FS_H
#define FTP_FS_H

#include <ff.h>
#include <ftp_server.h>

#define FTP_FS_MAX_OPEN_FILES 2U
#define FTP_FS_MAX_OPEN_DIRS  2U

typedef struct {
    FIL handle;
    int in_use;
} ftp_fs_file_t;

typedef struct {
    DIR handle;
    int in_use;
} ftp_fs_dir_t;

typedef struct {
    const char *volume;
    ftp_fs_file_t files[FTP_FS_MAX_OPEN_FILES];
    ftp_fs_dir_t dirs[FTP_FS_MAX_OPEN_DIRS];
} ftp_fs_t;

void ftp_fs_init(ftp_fs_t *adapter, ftp_fs_ops_t *filesystem, const char *volume);

#endif
