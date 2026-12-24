#ifndef FTP_PORT_H
#define FTP_PORT_H

#include <ff.h>
#include <lwip/ftp.h>

#define FTP_PORT_MAX_OPEN_FILES 2U
#define FTP_PORT_MAX_OPEN_DIRS  2U

typedef struct {
    FIL handle;
    int in_use;
} ftp_port_file_t;

typedef struct {
    DIR handle;
    int in_use;
} ftp_port_dir_t;

typedef struct {
    const char *volume;
    ftp_port_file_t files[FTP_PORT_MAX_OPEN_FILES];
    ftp_port_dir_t dirs[FTP_PORT_MAX_OPEN_DIRS];
} ftp_port_t;

void ftp_port_init(ftp_port_t *adapter, ftp_fs_ops_t *filesystem, const char *volume);

#endif
