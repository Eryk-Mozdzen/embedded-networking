/**
 * @file
 * FTP server API.
 */

#ifndef LWIP_HDR_FTP_H
#define LWIP_HDR_FTP_H

#include "lwip/err.h"
#include "lwip/ip_addr.h"
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LWIP_FTP_CONTROL_PORT 21U
#define LWIP_FTP_ACTIVE_DATA_PORT 20U
#define LWIP_FTP_PATH_MAX 256U
#define LWIP_FTP_NAME_MAX 128U

#ifndef LWIP_FTP_POLL_INTERVAL_MS
#define LWIP_FTP_POLL_INTERVAL_MS 20U
#endif

/* Require a USER/PASS exchange before file and directory commands. */
#ifndef LWIP_FTP_LOGIN_REQUIRED
#define LWIP_FTP_LOGIN_REQUIRED 0
#endif

/** Filesystem operations used by the FTP server.
 * File and directory handles are owned by the filesystem adapter.
 */
typedef struct ftp_fs_ops {
  void *context;
  int (*open)(void *context, const char *path, const char *mode, void **file);
  int (*read)(void *context, void *file, void *buffer, size_t capacity, size_t *read_count);
  int (*write)(void *context, void *file, const void *buffer, size_t length, size_t *written_count);
  int (*seek)(void *context, void *file, uint32_t offset);
  int (*close)(void *context, void *file);
  int (*stat)(void *context, const char *path, uint32_t *size, int *is_directory);
  int (*mkdir)(void *context, const char *path);
  int (*remove)(void *context, const char *path);
  int (*rename)(void *context, const char *old_path, const char *new_path);
  int (*opendir)(void *context, const char *path, void **directory);
  /* Return 1 for an entry, 0 at end, or a negative value on error. */
  int (*readdir)(void *context, void *directory, char *name, size_t name_capacity, uint32_t *size,
                 int *is_directory);
  int (*closedir)(void *context, void *directory);
} ftp_fs_ops_t;

typedef struct ftp_server ftp_server_t;

/** Start and stop the FTP server from the lwIP core thread.
 * The filesystem adapter and its context must outlive the server.
 */
err_t ftp_server_start(ftp_server_t **server, const ftp_fs_ops_t *filesystem);
void ftp_server_stop(ftp_server_t *server);

#ifdef __cplusplus
}
#endif /* LWIP_HDR_FTP_H */
#endif
