/**
 * @file
 * FTP server implementation using the lwIP TCP raw API.
 */

#include <lwip/ftp.h>

#include "lwip/def.h"
#include "lwip/mem.h"
#include "lwip/tcp.h"
#include "lwip/timeouts.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LWIP_FTP_SESSIONS 2
#define LWIP_FTP_LINE_SIZE 300
#define LWIP_FTP_IO_SIZE 512U
#define LWIP_FTP_LIST_LINE 192

/* Transfers are polled serially from the lwIP core context. Keep this buffer
 * out of the small embedded task/main stack used while reading from storage. */
static u8_t ftp_io_buffer[LWIP_FTP_IO_SIZE];

typedef enum { XFER_NONE, XFER_RETR, XFER_STOR, XFER_APPE, XFER_LIST, XFER_NLST } xfer_t;
typedef struct ftp_session ftp_session_t;
struct ftp_session {
  ftp_server_t *server;
  struct tcp_pcb *control, *data_listener, *data;
  ip_addr_t active_address;
  u16_t active_port, passive_port;
  char line[LWIP_FTP_LINE_SIZE], cwd[LWIP_FTP_PATH_MAX], rename_from[LWIP_FTP_PATH_MAX];
  size_t line_length;
  void *file, *directory;
  xfer_t transfer;
  uint32_t restart;
  u8_t logged_in, user_pending, rename_pending, data_ready, closing;
};
struct ftp_server {
  struct tcp_pcb *listener;
  ftp_fs_ops_t fs;
  ftp_session_t sessions[LWIP_FTP_SESSIONS];
};

static void control_close(ftp_session_t *s);
static void transfer_step(ftp_session_t *s);
static void ftp_server_poll(ftp_server_t *s);

static void ftp_server_poll_timeout(void *arg) {
  ftp_server_t *s = (ftp_server_t *)arg;
  ftp_server_poll(s);
  sys_timeout(LWIP_FTP_POLL_INTERVAL_MS, ftp_server_poll_timeout, s);
}

static void reply(ftp_session_t *s, const char *message) {
  if (s->control && !s->closing) {
    size_t n = strlen(message);
    if (tcp_sndbuf(s->control) >= n) {
      (void)tcp_write(s->control, message, (u16_t)n, TCP_WRITE_FLAG_COPY);
      (void)tcp_output(s->control);
    }
  }
}

static int make_path(ftp_session_t *s, const char *input, char *out, size_t capacity) {
  char tmp[LWIP_FTP_PATH_MAX];
  size_t base = 0, i = 0;
  if (!input || !*input)
    input = ".";
  if (input[0] != '/') {
    size_t n = strlen(s->cwd);
    if (n + 1 >= sizeof(tmp))
      return 0;
    memcpy(tmp, s->cwd, n);
    base = n;
    if (base && tmp[base - 1] != '/')
      tmp[base++] = '/';
  }
  if (strlen(input) + base >= sizeof(tmp))
    return 0;
  memcpy(tmp + base, input, strlen(input) + 1);
  if (tmp[0] != '/') {
    memmove(tmp + 1, tmp, strlen(tmp) + 1);
    tmp[0] = '/';
  }
  /* Normalize repeated separators and dot components; reject traversal above root. */
  out[i++] = '/';
  {
    char *p = tmp;
    while (*p == '/')
      ++p;
    while (*p) {
      char *start = p;
      size_t n;
      while (*p && *p != '/')
        ++p;
      n = (size_t)(p - start);
      while (*p == '/')
        ++p;
      if (n == 1 && start[0] == '.')
        continue;
      if (n == 2 && start[0] == '.' && start[1] == '.') {
        if (i > 1) {
          if (out[i - 1] == '/')
            --i;
          while (i > 1 && out[i - 1] != '/')
            --i;
        }
        continue;
      }
      if (i > 1) {
        if (i + 1 >= capacity)
          return 0;
        out[i++] = '/';
      }
      if (i + n >= capacity)
        return 0;
      memcpy(out + i, start, n);
      i += n;
    }
  }
  out[i] = '\0';
  return 1;
}

static void cleanup_data(ftp_session_t *s) {
  if (s->file) {
    (void)s->server->fs.close(s->server->fs.context, s->file);
    s->file = NULL;
  }
  if (s->directory) {
    (void)s->server->fs.closedir(s->server->fs.context, s->directory);
    s->directory = NULL;
  }
  if (s->data) {
    struct tcp_pcb *data = s->data;
    err_t close_error;
    tcp_arg(s->data, NULL);
    tcp_recv(s->data, NULL);
    tcp_sent(s->data, NULL);
    tcp_err(s->data, NULL);
    (void)tcp_output(s->data);
    close_error = tcp_close(data);
    if (close_error != ERR_OK)
      tcp_abort(data);
    s->data = NULL;
  }
  if (s->data_listener) {
    tcp_arg(s->data_listener, NULL);
    tcp_accept(s->data_listener, NULL);
    tcp_close(s->data_listener);
    s->data_listener = NULL;
  }
  s->data_ready = 0;
  s->transfer = XFER_NONE;
}

static void control_close(ftp_session_t *s) {
  if (!s || s->closing)
    return;
  s->closing = 1;
  cleanup_data(s);
  if (s->control) {
    tcp_arg(s->control, NULL);
    tcp_recv(s->control, NULL);
    tcp_err(s->control, NULL);
    tcp_close(s->control);
    s->control = NULL;
  }
  s->line_length = 0;
  s->logged_in = 0;
  s->user_pending = 0;
}

static void finish_transfer(ftp_session_t *s, int ok) {
  cleanup_data(s);
  reply(s, ok ? "226 Transfer complete.\r\n" : "451 Requested action aborted: local error.\r\n");
}

static void finish_data_send(ftp_session_t *s) {
  (void)tcp_output(s->data);
  finish_transfer(s, 1);
}

static err_t data_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
  ftp_session_t *s = (ftp_session_t *)arg;
  if (!p) {
    err_t close_error = tcp_close(pcb);
    s->data = NULL;
    if (s->transfer == XFER_STOR || s->transfer == XFER_APPE)
      finish_transfer(s, 1);
    else if (s->transfer != XFER_NONE)
      finish_transfer(s, 0);
    if (close_error != ERR_OK) {
      tcp_abort(pcb);
      return ERR_ABRT;
    }
    return ERR_OK;
  }
  if (err == ERR_OK && (s->transfer == XFER_STOR || s->transfer == XFER_APPE)) {
    struct pbuf *q;
    for (q = p; q; q = q->next) {
      size_t wrote = 0;
      if (!s->file ||
          s->server->fs.write(s->server->fs.context, s->file, q->payload, q->len, &wrote) != 0 ||
          wrote != q->len) {
        pbuf_free(p);
        tcp_recved(pcb, p->tot_len);
        finish_transfer(s, 0);
        return ERR_OK;
      }
    }
  }
  tcp_recved(pcb, p->tot_len);
  pbuf_free(p);
  return ERR_OK;
}

static void data_error(void *arg, err_t err) {
  ftp_session_t *s = (ftp_session_t *)arg;
  LWIP_UNUSED_ARG(err);
  if (s && !s->closing) {
    s->data = NULL;
    finish_transfer(s, 0);
  }
}

static err_t data_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
  ftp_session_t *s = (ftp_session_t *)arg;
  LWIP_UNUSED_ARG(err);
  if (!s || s->closing || s->data) {
    tcp_abort(pcb);
    return ERR_ABRT;
  }
  if (s->data_listener) {
    tcp_close(s->data_listener);
    s->data_listener = NULL;
  }
  s->data = pcb;
  s->data_ready = 1;
  tcp_arg(pcb, s);
  tcp_recv(pcb, data_recv);
  tcp_err(pcb, data_error);
  tcp_nagle_disable(pcb);
  return ERR_OK;
}

static err_t data_connected(void *arg, struct tcp_pcb *pcb, err_t err) {
  ftp_session_t *s = (ftp_session_t *)arg;
  if (!s || s->closing)
    return ERR_OK;
  if (err != ERR_OK) {
    s->data = NULL;
    finish_transfer(s, 0);
    return ERR_OK;
  }
  s->data = pcb;
  s->data_ready = 1;
  tcp_arg(pcb, s);
  tcp_recv(pcb, data_recv);
  tcp_err(pcb, data_error);
  tcp_nagle_disable(pcb);
  return ERR_OK;
}

static int send_list_entry(ftp_session_t *s) {
  char name[LWIP_FTP_NAME_MAX], line[LWIP_FTP_LIST_LINE];
  uint32_t size = 0;
  int dir = 0;
  int rc;
  size_t n;
  rc = s->server->fs.readdir(s->server->fs.context, s->directory, name, sizeof(name), &size, &dir);
  if (rc <= 0)
    return rc;
  name[sizeof(name) - 1] = '\0';
  if (s->transfer == XFER_NLST)
    (void)snprintf(line, sizeof(line), "%s\r\n", name);
  else
    (void)snprintf(line, sizeof(line), "%crwxr-xr-x 1 owner group %10lu Jan 01 00:00 %s\r\n",
                   dir ? 'd' : '-', (unsigned long)size, name);
  n = strlen(line);
  if (tcp_sndbuf(s->data) < n || tcp_write(s->data, line, (u16_t)n, TCP_WRITE_FLAG_COPY) != ERR_OK)
    return 2;
  tcp_output(s->data);
  return 1;
}

static void transfer_step(ftp_session_t *s) {
  if (!s || !s->data_ready || !s->data || s->closing)
    return;
  if (s->transfer == XFER_RETR) {
    u16_t send_buffer = tcp_sndbuf(s->data);
    size_t capacity = send_buffer < sizeof(ftp_io_buffer) ? send_buffer : sizeof(ftp_io_buffer);
    size_t got = 0;

    if (capacity == 0)
      return;
    /* Keep each FatFs read to at most one sector. */
    if (s->server->fs.read(s->server->fs.context, s->file, ftp_io_buffer, capacity, &got) != 0) {
      finish_transfer(s, 0);
      return;
    }
    if (got == 0) {
      finish_data_send(s);
      return;
    }
    if (got > capacity ||
        tcp_write(s->data, ftp_io_buffer, (u16_t)got, TCP_WRITE_FLAG_COPY) != ERR_OK) {
      finish_transfer(s, 0);
      return;
    }
    (void)tcp_output(s->data);
    return;
  }
  if (s->transfer == XFER_LIST || s->transfer == XFER_NLST) {
    int rc;
    if (tcp_sndbuf(s->data) < LWIP_FTP_LIST_LINE)
      return;
    rc = send_list_entry(s);
    if (rc == 0)
      finish_data_send(s);
  }
}

static void start_transfer(ftp_session_t *s, xfer_t type, const char *argument) {
  char path[LWIP_FTP_PATH_MAX];
  uint32_t size = 0;
  int isdir = 0;
  err_t err;
  if (s->transfer != XFER_NONE) {
    reply(s, "425 Data transfer already active.\r\n");
    return;
  }
  s->transfer = type;
  if (type == XFER_RETR || type == XFER_STOR || type == XFER_APPE) {
    if (!make_path(s, argument, path, sizeof(path))) {
      finish_transfer(s, 0);
      return;
    }
    if (type == XFER_RETR) {
      if (s->server->fs.stat(s->server->fs.context, path, &size, &isdir) != 0 || isdir ||
          s->server->fs.open(s->server->fs.context, path, "r", &s->file) != 0) {
        reply(s, "550 File unavailable.\r\n");
        cleanup_data(s);
        return;
      }
      if (s->restart && s->server->fs.seek &&
          s->server->fs.seek(s->server->fs.context, s->file, s->restart) != 0) {
        reply(s, "551 Restart position invalid.\r\n");
        cleanup_data(s);
        return;
      }
    } else {
      if (s->server->fs.open(s->server->fs.context, path, type == XFER_APPE ? "a" : "w",
                             &s->file) != 0) {
        reply(s, "550 Cannot create file.\r\n");
        cleanup_data(s);
        return;
      }
    }
  } else {
    const char *arg = (argument && *argument) ? argument : ".";
    /* GVfs uses LIST -a for servers identified by SYST as Unix. */
    if (type == XFER_LIST && arg[0] == '-' && arg[1] == 'a' &&
        (arg[2] == '\0' || arg[2] == ' ' || arg[2] == '\t')) {
      arg += 2;
      while (*arg == ' ' || *arg == '\t')
        ++arg;
      if (!*arg)
        arg = ".";
    }
    if (!make_path(s, arg, path, sizeof(path)) ||
        s->server->fs.opendir(s->server->fs.context, path, &s->directory) != 0) {
      reply(s, "550 Directory unavailable.\r\n");
      cleanup_data(s);
      return;
    }
  }
  reply(s, type == XFER_RETR ? "150 Opening binary data connection.\r\n"
                             : "150 Opening data connection.\r\n");
  if (s->data_listener || (s->data && s->data_ready))
    return; /* Use the passive listener or its already accepted data socket. */
  /* In passive mode the client may connect before issuing LIST/RETR/etc. */
  if (!s->active_port) {
    reply(s, "425 Use PORT or PASV first.\r\n");
    cleanup_data(s);
    return;
  }
  s->data = tcp_new();
  if (!s->data) {
    finish_transfer(s, 0);
    return;
  }
  tcp_arg(s->data, s);
  tcp_err(s->data, NULL);
  tcp_recv(s->data, data_recv);
  (void)tcp_bind(s->data, IP_ADDR_ANY, LWIP_FTP_ACTIVE_DATA_PORT);
  err = tcp_connect(s->data, &s->active_address, s->active_port, data_connected);
  if (err != ERR_OK) {
    tcp_abort(s->data);
    s->data = NULL;
    finish_transfer(s, 0);
  }
}

static void start_passive(ftp_session_t *s, int extended) {
  struct tcp_pcb *p;
  err_t e;
  ip_addr_t local;
  char out[128];

  if (s->data_listener) {
    tcp_close(s->data_listener);
    s->data_listener = NULL;
  }
  s->active_port = 0;
  p = tcp_new();
  if (!p) {
    reply(s, "425 Cannot open passive connection.\r\n");
    return;
  }
  e = tcp_bind(p, &s->control->local_ip, 0);
  if (e != ERR_OK) {
    tcp_abort(p);
    reply(s, "425 Cannot open passive connection.\r\n");
    return;
  }
  s->data_listener = tcp_listen(p);
  if (!s->data_listener) {
    tcp_abort(p);
    reply(s, "425 Cannot open passive connection.\r\n");
    return;
  }
  s->passive_port = s->data_listener->local_port;
  tcp_arg(s->data_listener, s);
  tcp_accept(s->data_listener, data_accept);

  if (extended) {
    (void)snprintf(out, sizeof(out), "229 Entering Extended Passive Mode (|||%u|).\r\n",
                   (unsigned)s->passive_port);
    reply(s, out);
    return;
  }
  local = s->control->local_ip;
  if (IP_IS_V4(&local)) {
    const ip4_addr_t *ip = ip_2_ip4(&local);
    (void)snprintf(out, sizeof(out), "227 Entering Passive Mode (%u,%u,%u,%u,%u,%u).\r\n",
                   (unsigned)ip4_addr1(ip), (unsigned)ip4_addr2(ip), (unsigned)ip4_addr3(ip),
                   (unsigned)ip4_addr4(ip), (unsigned)(s->passive_port >> 8),
                   (unsigned)(s->passive_port & 0xff));
    reply(s, out);
  } else {
    reply(s, "522 Network protocol not supported for PASV.\r\n");
  }
}

static int parse_port(const char *arg, ip_addr_t *addr, u16_t *port) {
  unsigned a, b, c, d, p1, p2;
  char tail;
  if (sscanf(arg, "%u,%u,%u,%u,%u,%u%c", &a, &b, &c, &d, &p1, &p2, &tail) != 6 || a > 255 ||
      b > 255 || c > 255 || d > 255 || p1 > 255 || p2 > 255 || !(p1 || p2))
    return 0;
  IP4_ADDR(ip_2_ip4(addr), a, b, c, d);
  IP_SET_TYPE(addr, IPADDR_TYPE_V4);
  *port = (u16_t)((p1 << 8) | p2);
  return 1;
}

static void command(ftp_session_t *s, char *line) {
  char *arg = line, *space;
  char path[LWIP_FTP_PATH_MAX];
  uint32_t size = 0;
  int dir = 0;
  while (*arg == ' ')
    ++arg;
  space = arg;
  while (*space && *space != ' ')
    ++space;
  if (*space) {
    *space++ = '\0';
    while (*space == ' ')
      ++space;
  }
  {
    char *p;
    for (p = arg; *p; ++p)
      if (*p >= 'a' && *p <= 'z')
        *p = (char)(*p - 'a' + 'A');
  }
#if LWIP_FTP_LOGIN_REQUIRED
  if (strcmp(arg, "USER") && strcmp(arg, "PASS") && strcmp(arg, "QUIT") && strcmp(arg, "HELP") &&
      strcmp(arg, "SYST") && !s->logged_in) {
    s->user_pending = 0;
    reply(s, "530 Please login with USER and PASS.\r\n");
    return;
  }
  if (s->user_pending && strcmp(arg, "PASS"))
    s->user_pending = 0;
#endif
  if (!strcmp(arg, "USER")) {
    s->logged_in = 0;
    s->user_pending = 1;
    reply(s, "331 Password required.\r\n");
  } else if (!strcmp(arg, "PASS")) {
#if LWIP_FTP_LOGIN_REQUIRED
    if (!s->user_pending) {
      reply(s, "503 Login with USER first.\r\n");
      return;
    }
#endif
    s->logged_in = 1;
    s->user_pending = 0;
    reply(s, "230 User logged in.\r\n");
  } else if (!strcmp(arg, "QUIT")) {
    reply(s, "221 Service closing control connection.\r\n");
    control_close(s);
  } else if (!strcmp(arg, "NOOP"))
    reply(s, "200 Command okay.\r\n");
  else if (!strcmp(arg, "SYST"))
    reply(s, "215 UNIX Type: L8\r\n");
  else if (!strcmp(arg, "FEAT"))
    reply(s, "211-Features\r\n EPSV\r\n SIZE\r\n REST STREAM\r\n UTF8\r\n211 End\r\n");
  else if (!strcmp(arg, "TYPE"))
    reply(s, (!strcmp(space, "I") || !strcmp(space, "A")) ? "200 Type set.\r\n"
                                                          : "504 Type unsupported.\r\n");
  else if (!strcmp(arg, "STRU") || !strcmp(arg, "MODE"))
    reply(s,
          (!strcmp(space, "F") || !strcmp(space, "S")) ? "200 Okay.\r\n" : "504 Unsupported.\r\n");
  else if (!strcmp(arg, "PWD") || !strcmp(arg, "XPWD")) {
    char out[LWIP_FTP_PATH_MAX + 48];
    (void)snprintf(out, sizeof(out), "257 \"%s\" is the current directory.\r\n", s->cwd);
    reply(s, out);
  } else if (!strcmp(arg, "CWD") || !strcmp(arg, "CDUP")) {
    if (!make_path(s, !strcmp(arg, "CDUP") ? ".." : space, path, sizeof(path)) ||
        s->server->fs.stat(s->server->fs.context, path, &size, &dir) != 0 || !dir)
      reply(s, "550 Directory unavailable.\r\n");
    else {
      strcpy(s->cwd, path);
      reply(s, "250 Directory changed.\r\n");
    }
  } else if (!strcmp(arg, "PORT")) {
    if (parse_port(space, &s->active_address, &s->active_port)) {
      if (s->data_listener) {
        tcp_close(s->data_listener);
        s->data_listener = NULL;
      }
      reply(s, "200 PORT command successful.\r\n");
    } else
      reply(s, "501 Invalid PORT parameter.\r\n");
  } else if (!strcmp(arg, "PASV")) {
    start_passive(s, 0);
  } else if (!strcmp(arg, "EPSV")) {
    if (*space && strcmp(space, "1"))
      reply(s, "522 Network protocol not supported for EPSV.\r\n");
    else
      start_passive(s, 1);
  } else if (!strcmp(arg, "REST")) {
    char *end;
    unsigned long n = strtoul(space, &end, 10);
    if (!*space || *end || n > 0xffffffffUL)
      reply(s, "501 Invalid restart position.\r\n");
    else {
      s->restart = (uint32_t)n;
      reply(s, "350 Restarting at requested position.\r\n");
    }
  } else if (!strcmp(arg, "RETR")) {
    start_transfer(s, XFER_RETR, space);
    s->restart = 0;
  } else if (!strcmp(arg, "STOR"))
    start_transfer(s, XFER_STOR, space);
  else if (!strcmp(arg, "APPE"))
    start_transfer(s, XFER_APPE, space);
  else if (!strcmp(arg, "LIST"))
    start_transfer(s, XFER_LIST, space);
  else if (!strcmp(arg, "NLST"))
    start_transfer(s, XFER_NLST, space);
  else if (!strcmp(arg, "SIZE")) {
    char out[48];
    if (!make_path(s, space, path, sizeof(path)) ||
        s->server->fs.stat(s->server->fs.context, path, &size, &dir) != 0 || dir)
      reply(s, "550 File unavailable.\r\n");
    else {
      (void)snprintf(out, sizeof(out), "213 %lu\r\n", (unsigned long)size);
      reply(s, out);
    }
  } else if (!strcmp(arg, "MKD")) {
    if (make_path(s, space, path, sizeof(path)) &&
        s->server->fs.mkdir(s->server->fs.context, path) == 0)
      reply(s, "257 Directory created.\r\n");
    else
      reply(s, "550 Cannot create directory.\r\n");
  } else if (!strcmp(arg, "RMD")) {
    if (make_path(s, space, path, sizeof(path)) &&
        s->server->fs.remove(s->server->fs.context, path) == 0)
      reply(s, "250 Directory removed.\r\n");
    else
      reply(s, "550 Cannot remove directory.\r\n");
  } else if (!strcmp(arg, "DELE")) {
    if (make_path(s, space, path, sizeof(path)) &&
        s->server->fs.remove(s->server->fs.context, path) == 0)
      reply(s, "250 File deleted.\r\n");
    else
      reply(s, "550 Cannot delete file.\r\n");
  } else if (!strcmp(arg, "RNFR")) {
    if (make_path(s, space, s->rename_from, sizeof(s->rename_from)) &&
        s->server->fs.stat(s->server->fs.context, s->rename_from, &size, &dir) == 0) {
      s->rename_pending = 1;
      reply(s, "350 Ready for RNTO.\r\n");
    } else
      reply(s, "550 File unavailable.\r\n");
  } else if (!strcmp(arg, "RNTO")) {
    if (s->rename_pending && make_path(s, space, path, sizeof(path)) &&
        s->server->fs.rename(s->server->fs.context, s->rename_from, path) == 0)
      reply(s, "250 Rename successful.\r\n");
    else
      reply(s, "550 Rename failed.\r\n");
    s->rename_pending = 0;
  } else if (!strcmp(arg, "ABOR")) {
    cleanup_data(s);
    reply(s, "226 Abort successful.\r\n");
  } else
    reply(s, "502 Command not implemented.\r\n");
}

static err_t control_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
  ftp_session_t *s = (ftp_session_t *)arg;
  struct pbuf *q;
  if (!p) {
    s->control = NULL;
    control_close(s);
    return ERR_OK;
  }
  if (err != ERR_OK) {
    pbuf_free(p);
    return err;
  }
  for (q = p; q; q = q->next) {
    const char *bytes = (const char *)q->payload;
    u16_t i;
    for (i = 0; i < q->len; i++) {
      char ch = bytes[i];
      if (ch == '\r')
        continue;
      if (ch == '\n') {
        s->line[s->line_length] = '\0';
        command(s, s->line);
        s->line_length = 0;
        if (s->closing)
          break;
      } else if (s->line_length + 1 < sizeof(s->line))
        s->line[s->line_length++] = ch;
      else
        s->line_length = 0;
    }
  }
  tcp_recved(pcb, p->tot_len);
  pbuf_free(p);
  return ERR_OK;
}

static void control_error(void *arg, err_t err) {
  ftp_session_t *s = (ftp_session_t *)arg;
  LWIP_UNUSED_ARG(err);
  if (s) {
    s->control = NULL;
    cleanup_data(s);
    s->logged_in = 0;
    s->user_pending = 0;
  }
}

static err_t control_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
  ftp_server_t *server = (ftp_server_t *)arg;
  unsigned i;
  LWIP_UNUSED_ARG(err);
  for (i = 0; i < LWIP_FTP_SESSIONS; i++)
    if (!server->sessions[i].control) {
      ftp_session_t *s = &server->sessions[i];
      memset(s, 0, sizeof(*s));
      s->server = server;
      s->control = pcb;
      strcpy(s->cwd, "/");
      tcp_arg(pcb, s);
      tcp_recv(pcb, control_recv);
      tcp_err(pcb, control_error);
      tcp_nagle_disable(pcb);
      reply(s, "220 LwIP FTP server ready.\r\n");
      return ERR_OK;
    }
  tcp_abort(pcb);
  return ERR_ABRT;
}

err_t ftp_server_start(ftp_server_t **out, const ftp_fs_ops_t *fs) {
  ftp_server_t *s;
  struct tcp_pcb *pcb;
  err_t err;
  if (!out || !fs || !fs->open || !fs->read || !fs->write || !fs->close || !fs->stat ||
      !fs->mkdir || !fs->remove || !fs->rename || !fs->opendir || !fs->readdir || !fs->closedir)
    return ERR_ARG;
  s = (ftp_server_t *)mem_calloc(1, sizeof(*s));
  if (!s)
    return ERR_MEM;
  s->fs = *fs;
  pcb = tcp_new();
  if (!pcb) {
    mem_free(s);
    return ERR_MEM;
  }
  err = tcp_bind(pcb, IP_ADDR_ANY, LWIP_FTP_CONTROL_PORT);
  if (err != ERR_OK) {
    tcp_abort(pcb);
    mem_free(s);
    return err;
  }
  s->listener = tcp_listen(pcb);
  if (!s->listener) {
    tcp_abort(pcb);
    mem_free(s);
    return ERR_MEM;
  }
  tcp_arg(s->listener, s);
  tcp_accept(s->listener, control_accept);
  *out = s;
  sys_timeout(LWIP_FTP_POLL_INTERVAL_MS, ftp_server_poll_timeout, s);
  return ERR_OK;
}

void ftp_server_stop(ftp_server_t *s) {
  unsigned i;
  if (!s)
    return;
  sys_untimeout(ftp_server_poll_timeout, s);
  if (s->listener) {
    tcp_arg(s->listener, NULL);
    tcp_accept(s->listener, NULL);
    tcp_close(s->listener);
  }
  for (i = 0; i < LWIP_FTP_SESSIONS; i++)
    control_close(&s->sessions[i]);
  mem_free(s);
}

static void ftp_server_poll(ftp_server_t *s) {
  unsigned i;
  if (!s)
    return;
  for (i = 0; i < LWIP_FTP_SESSIONS; i++)
    transfer_step(&s->sessions[i]);
}
